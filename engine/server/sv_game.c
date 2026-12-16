/*
sv_game.c - gamedll interaction
Copyright (C) 2008 Uncle Mike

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
#include "server.h"
#include "pm_local.h"
#include "sv_lazy_logic.h"
#include "net_encode.h"
#include "event_flags.h"
#include "library.h"
#include "pm_defs.h"
#include "studio.h"
#include "const.h"
#include "render_api.h"	// modelstate_t
#include "ref_common.h" // decals
#if XASH_GAMECUBE
#include <ogc/system.h> /* SYS_Report — entity-spawn complete must survive EXI flood */
#include "imagelib.h"
#include "platform.h"
#include "gamecube/mem_gamecube.h"
#include "gamecube/dll_gamecube.h"
void CL_GCRelinkEventHooks( void );
void Image_GCPurgeDecodeScratch( void );
void R_GCTrimTextureMips( void );
void R_GXReleaseHudPoolForMapLoad( void );
#endif

// GameAPI functions declarations
static int GAME_EXPORT pfnModelIndex( const char *m );

// fatpvs stuff
static byte fatphs[(MAX_MAP_LEAFS+7)/8];
static byte clientpvs[(MAX_MAP_LEAFS+7)/8];	// for find client in PVS

#if XASH_GAMECUBE
#include <malloc.h>
/* SP edict / baseline / static tables — tip Mem_Calloc of ~707 KiB fatals
 * at SV_LoadProgs before map (HW 20261106: map=NONE route=disc,
 * sv_game.c:6540). Same pattern as gc_singleplayer_packet_entities. */
/* Valve GI max_edicts is 900; sizing BSS for 1200 wasted ~335 KiB of MEM1
 * after SP BSS edicts (end-triple c5a1 leaf tip-OOM 20261106-090852). */
#ifndef GC_SP_EDICT_CAP
#define GC_SP_EDICT_CAP 900
#endif
static edict_t gc_singleplayer_edicts[GC_SP_EDICT_CAP]
	__attribute__((aligned( 32 )));
static entity_state_t gc_singleplayer_baselines[GC_SP_EDICT_CAP]
	__attribute__((aligned( 32 )));
static entity_state_t gc_singleplayer_static_entities[MAX_STATIC_ENTITIES]
	__attribute__((aligned( 32 )));
static qboolean gc_using_static_edicts;

static qboolean SV_IsStaticEdicts( const edict_t *e )
{
	return e == gc_singleplayer_edicts;
}

static qboolean SV_IsStaticBaselines( const entity_state_t *b )
{
	return b == gc_singleplayer_baselines;
}

static qboolean SV_IsStaticStaticEntities( const entity_state_t *s )
{
	return s == gc_singleplayer_static_entities;
}

/* Tip Server Strings pool dies on denser Office maps (c1a1f SV_AllocString
 * 14-byte Host_Error, hardware 20261104). Deduped bump arena keeps class/
 * target/model names off the tip after reclaim fails. */
/* 96 KiB left dod_donner spill short of mleaf (left 195 < 242). 48 KiB still
 * covers listen CapFaces AllocString traffic (flash tip-flash-excl). */
#define GC_STRING_ARENA_SIZE (48 * 1024)
/* Heap block taken once at the first map load (SV_GCEnsureStringArena), not
 * BSS: boot, the startup video and the menu never allocate server strings. */
static char *gc_string_arena;
static size_t gc_string_arena_used;
static int gc_string_arena_overflows;
static qboolean gc_string_arena_in_spill;

void SV_GCDropSpillStringArena( void )
{
	if( !gc_string_arena || !gc_string_arena_in_spill )
		return;
	gc_string_arena = NULL;
	gc_string_arena_used = 0;
	gc_string_arena_in_spill = false;
	Con_Reportf( "Xash3D GameCube: server string arena spill dropped for map reload\n" );
}

qboolean SV_GCEnsureStringArena( void )
{
	extern size_t Mod_GCWorldArraySpillUsed( void );
	extern void *Mod_GCWorldArraySpillTryAlloc( size_t bytes, const char *what );
	extern void Mod_GCWorldArraySpillPinBase( const void *ptr, size_t bytes );

	if( gc_string_arena )
		return true;
	/* Prefer spill BASE first — memalign ate 48 Kb tip after ClearRetained
	 * repark and killed donner pfnInitialize (tip-donner-str48b). Spill pin
	 * keeps AllocString off tip; do not append after faces (leafs need room). */
	if( Mod_GCWorldArraySpillUsed() == 0 )
	{
		gc_string_arena = (char *)Mod_GCWorldArraySpillTryAlloc( GC_STRING_ARENA_SIZE,
			"string arena" );
		if( gc_string_arena )
		{
			Mod_GCWorldArraySpillPinBase( gc_string_arena, GC_STRING_ARENA_SIZE );
			gc_string_arena_used = 0;
			gc_string_arena_in_spill = true;
			Con_Reportf( "Xash3D GameCube: server string arena spill %s\n",
				Q_memprint( GC_STRING_ARENA_SIZE ));
			return true;
		}
	}
	gc_string_arena = (char *)memalign( 16, GC_STRING_ARENA_SIZE );
	if( gc_string_arena )
	{
		gc_string_arena_in_spill = false;
		Con_Reportf( "Xash3D GameCube: server string arena ready %s\n",
			Q_memprint( GC_STRING_ARENA_SIZE ));
		return true;
	}
	Con_Reportf( S_WARN "Xash3D GameCube: server string arena unavailable (%s)\n",
		Q_memprint( GC_STRING_ARENA_SIZE ));
	return false;
}

static char *GC_StringArenaAlloc( const char *value, uint len )
{
	size_t i;
	char *dst;

	if( !gc_string_arena || !value || len == 0 || len > GC_STRING_ARENA_SIZE )
		return NULL;
	/* Dedup scan — classnames/model paths dominate AllocString traffic. */
	for( i = 0; i + len <= gc_string_arena_used; )
	{
		const char *s = &gc_string_arena[i];
		size_t slen = Q_strlen( s ) + 1;

		if( slen == len && !memcmp( s, value, len ))
			return (char *)s;
		i += slen ? slen : 1;
	}
	if( gc_string_arena_used + len > GC_STRING_ARENA_SIZE )
	{
		/* Wrap like the 64-bit str64 pool — prefer live names over fatal. */
		gc_string_arena_used = 0;
		gc_string_arena_overflows++;
		Con_Reportf( "Xash3D GameCube: string arena wrap overflows=%d need=%u\n",
			gc_string_arena_overflows, len );
	}
	dst = &gc_string_arena[gc_string_arena_used];
	memcpy( dst, value, len );
	gc_string_arena_used += len;
	return dst;
}

/* Player CBasePlayer private block when MEM1 malloc fails during -gcnewgame. */
static byte gc_player_private_fallback[4096];
/* G329: CSoundEnt (~2176) is the first large non-player private block
 * (typically edict 2). Cold New Game into denser AM maps (c1a0d) tips
 * libc/MEM1 after G326 keep-client + BSP textures; soft-failing here
 * leaves GetClassPtr on NULL and aborts before entity spawn. */
static byte gc_soundent_private_fallback[4096];
static qboolean gc_soundent_fallback_used;
/* G330: bounded bump slab for map-private blocks. Keep static BSS ≤108 KiB —
 * growing it to 192 KiB OOM'd Zone Engine before c1a1f BSP open. Larger
 * (>1 KiB) privates go to map-arena overflow (GC_ENTITY_OVERFLOW_BYTES). */
/* Keep BSS modest — 160 KiB starved tip and hung c2a5e mid-spawn.
 * 108 KiB + tip-fragment leafs seize left c2a5f slab exhausted at
 * monster_alien_grunt (768) with arena overflow skipped (tail=0).
 * 128 KiB covers that dense ST spawn without re-entering the 160 hang. */
static byte gc_ent_priv_slab[131072] __attribute__((aligned(16)));
/* One bit per aligned block allows arbitrary entity destruction to reclaim
 * space without allocating heap headers or moving live game-DLL objects. */
static byte gc_ent_priv_slab_bits[sizeof( gc_ent_priv_slab ) / 16 / 8];
static size_t gc_ent_priv_slab_used;
static int gc_ent_priv_slab_hits;
static uint16_t gc_ent_priv_slab_size[MAX_EDICTS];
static byte *gc_ent_priv_overflow;
static qboolean gc_ent_priv_overflow_from_tip;
static byte gc_ent_priv_overflow_bits[GC_ENTITY_OVERFLOW_BYTES / 16 / 8];
static size_t gc_ent_priv_overflow_capacity;
static size_t gc_ent_priv_overflow_used;
#if XASH_DODGC_NETWORK
/* Weapon boxes (a dead player's drop, 384 B of private data) come and go all match long, and at the end of a crowded match both the
 * slab and the heap had nothing left for one: the game wrote into a NULL block and hung (dod_donner, 4 bots, ~265 s). A small fixed
 * pool serves them first so they never need the heap. Other non-essential classes that miss everywhere get a shared scratch block
 * and their edict is freed again (see SV_GCNonEssentialClass). */
#define GC_BOX_PRIV_SLOTS 12
#define GC_BOX_PRIV_BYTES 512
static byte gc_box_priv[GC_BOX_PRIV_SLOTS][GC_BOX_PRIV_BYTES] __attribute__((aligned( 32 )));
static unsigned gc_box_priv_used;
static byte gc_nonessential_scratch[1024] __attribute__((aligned( 32 )));
static int gc_box_pool_misses, gc_nonessential_drops, gc_box_pool_logs;

/* dod_gc_boxstress (debug, default 0, never in a shipped cfg; the game registers it): 1 starves the slab and the overflow for weapon
 * boxes so the fixed pool has to serve them, 2 takes the pool away too so the scratch fallback and the freed edict fire. */
static int SV_GCBoxStress( void )
{
	convar_t *cv = Cvar_FindVar( "dod_gc_boxstress" );

	return cv ? (int)cv->value : 0;
}

static void *SV_GCBoxPrivAlloc( size_t size )
{
	int i;

	if( size > GC_BOX_PRIV_BYTES || SV_GCBoxStress() >= 2 )
		return NULL;
	for( i = 0; i < GC_BOX_PRIV_SLOTS; i++ )
		if( !( gc_box_priv_used & ( 1u << i )))
		{
			gc_box_priv_used |= 1u << i;
			if( SV_GCBoxStress() && gc_box_pool_logs++ < 4 )
				Con_Reportf( "Xash3D GameCube: weapon box private block from the pool, slot %d (live mask 0x%x)\n", i, gc_box_priv_used );
			return gc_box_priv[i];
		}
	return NULL;
}

static qboolean SV_GCBoxPrivFree( const void *ptr )
{
	const byte *p = (const byte *)ptr;

	if( p < &gc_box_priv[0][0] || p >= &gc_box_priv[0][0] + sizeof( gc_box_priv ))
		return false;
	gc_box_priv_used &= ~( 1u << (( p - &gc_box_priv[0][0] ) / GC_BOX_PRIV_BYTES ));
	return true;
}

static qboolean SV_GCNonEssentialClass( const char *cn )
{
	return !Q_stricmp( cn, "weaponbox" ) || !Q_stricmp( cn, "gib" ) || !Q_strnicmp( cn, "env_", 4 )
		|| !Q_stricmp( cn, "spark_shower" ) || !Q_stricmp( cn, "beam" ) || !Q_stricmp( cn, "smokepuff" );
}

qboolean SV_GCIsNonEssentialScratch( const void *ptr )
{
	return ptr == gc_nonessential_scratch;
}
#endif

/* Borrow only the unused tail of this world's retained map arena. The server
 * releases it after all entity private-data destructors have run. */
void SV_GCReservePrivateOverflow( size_t after, size_t bytes )
{
	if( gc_ent_priv_overflow )
		return;
	if( bytes > GC_ENTITY_OVERFLOW_BYTES ) bytes = GC_ENTITY_OVERFLOW_BYTES;
	/* DoD maps have no HL monster private-data bursts. Keep a smaller overflow
	 * reserve so their worldspawn and team spawn entities retain MEM1 tip. */
	if( !Q_strnicmp( sv.name, "dod_", 4 ) && bytes > 8u * 1024u )
		bytes = 8u * 1024u;
	bytes &= ~(size_t)31;
	if( !bytes ) return;
	gc_ent_priv_overflow_from_tip = false;
	gc_ent_priv_overflow = GC_MapLoadBufferTailAlloc( after, bytes );
	if( !gc_ent_priv_overflow )
	{
		/* c1a2 / c2a5f: arena mid-tail can be ~0 with leafs tip-parked.
		 * Shrink tip reservation (64→16 KiB) with a modest free-heap guard so
		 * dense monster privates (headcrab 688) still allocate when 64+48 KiB
		 * is unavailable (Office Complex overflow-skip at tip~slab-full). */
		size_t try_bytes = bytes;

		Image_GCPurgeDecodeScratch();
		while( try_bytes >= 16u * 1024u && !gc_ent_priv_overflow )
		{
			const size_t guard = 16u * 1024u;

			if( GC_MemHeapFreeBytes() >= try_bytes + guard )
			{
				gc_ent_priv_overflow = (byte *)memalign( 32, try_bytes );
				if( !gc_ent_priv_overflow )
					gc_ent_priv_overflow = (byte *)malloc( try_bytes );
				if( gc_ent_priv_overflow )
				{
					bytes = try_bytes;
					gc_ent_priv_overflow_from_tip = true;
					Con_Reportf( "Xash3D GameCube: entity overflow reserved %u bytes from tip\n",
						(unsigned)bytes );
					break;
				}
			}
			try_bytes >>= 1;
		}
	}
	if( gc_ent_priv_overflow )
	{
		gc_ent_priv_overflow_capacity = bytes;
		memset( gc_ent_priv_overflow_bits, 0, sizeof( gc_ent_priv_overflow_bits ));
		gc_ent_priv_overflow_used = 0;
		if( !gc_ent_priv_overflow_from_tip )
			Con_Reportf( "Xash3D GameCube: entity overflow reserved %u bytes in map arena\n",
				(unsigned)bytes );
	}
}

qboolean SV_GCPrivateOverflowReserved( void )
{
	return gc_ent_priv_overflow != NULL;
}

/* Tip-backed overflow must not pin the multi-MiB map arena (CapFaces listen
 * tip≈2–10 KiB while arena retained — teamvm12 InitInput cvar OOM at 136 B). */
qboolean SV_GCPrivateOverflowPinsMapArena( void )
{
	return gc_ent_priv_overflow != NULL && !gc_ent_priv_overflow_from_tip;
}

static qboolean SV_GCPrivateDataIsOverflow( const void *ptr )
{
	const uintptr_t p = (uintptr_t)ptr;
	const uintptr_t base = (uintptr_t)gc_ent_priv_overflow;
	return gc_ent_priv_overflow && p >= base && p - base < gc_ent_priv_overflow_capacity;
}

static void *SV_GCPrivateOverflowAlloc( size_t size )
{
	size_t i, start = 0, run = 0;
	const size_t blocks = gc_ent_priv_overflow_capacity / 16;
	const size_t need = ( size + 15 ) / 16;
	if( !gc_ent_priv_overflow || !need || need > blocks )
		return NULL;
	for( i = 0; i < blocks; i++ )
	{
		if( gc_ent_priv_overflow_bits[i / 8] & ( 1u << ( i & 7 )))
		{
			run = 0;
			continue;
		}
		if( !run ) start = i;
		if( ++run == need )
		{
			for( i = start; i < start + need; i++ )
				gc_ent_priv_overflow_bits[i / 8] |= 1u << ( i & 7 );
			gc_ent_priv_overflow_used += need * 16;
			return gc_ent_priv_overflow + start * 16;
		}
	}
	return NULL;
}

static void SV_GCPrivateOverflowFree( void *ptr, size_t size )
{
	const size_t start = ((byte *)ptr - gc_ent_priv_overflow ) / 16;
	const size_t need = ( size + 15 ) / 16;
	size_t i;
	for( i = start; i < start + need; i++ )
		gc_ent_priv_overflow_bits[i / 8] &= ~( 1u << ( i & 7 ));
	gc_ent_priv_overflow_used -= need * 16;
}

static void *SV_GCPrivateSlabAlloc( size_t size )
{
	size_t start = 0, run = 0, i;
	const size_t blocks = sizeof( gc_ent_priv_slab ) / 16;
	const size_t need = ( size + 15 ) / 16;
	if( !need || need > blocks )
		return NULL;
	for( i = 0; i < blocks; i++ )
	{
		if( gc_ent_priv_slab_bits[i / 8] & ( 1u << ( i & 7 )))
		{
			run = 0;
			continue;
		}
		if( !run ) start = i;
		if( ++run == need )
		{
			for( i = start; i < start + need; i++ )
				gc_ent_priv_slab_bits[i / 8] |= 1u << ( i & 7 );
			gc_ent_priv_slab_used += need * 16;
			return gc_ent_priv_slab + start * 16;
		}
	}
	return NULL;
}

static void SV_GCPrivateSlabFree( void *ptr, size_t size )
{
	const size_t start = ((byte *)ptr - gc_ent_priv_slab ) / 16;
	const size_t need = ( size + 15 ) / 16;
	size_t i;
	for( i = start; i < start + need; i++ )
		gc_ent_priv_slab_bits[i / 8] &= ~( 1u << ( i & 7 ));
	gc_ent_priv_slab_used -= need * 16;
}
/* Entity key/value copies are short-lived during spawn (rewound per ParseEdict).
 * 8 KiB filled mid-flash (entity≈175) — tip-flash-fix7. 32 KiB left
 * host_main_loop unclaimed=0 and hung CHud extended cvars (tip-donner-fix10).
 * 16 KiB covers dense ents; changelevel entities BSS stays 0 for tip. */
static byte gc_kv_slab[16384];
static size_t gc_kv_slab_used;

static qboolean SV_GCPrivateDataIsSlab( const void *ptr )
{
	const uintptr_t p = (uintptr_t)ptr;
	const uintptr_t base = (uintptr_t)gc_ent_priv_slab;
	return p >= base && p - base < sizeof( gc_ent_priv_slab );
}

static char *SV_GCCopyKeyValue( const char *s )
{
	size_t size;
	char *dst;

	if( !s )
		return NULL;
	size = Q_strlen( s ) + 1;
	/* Prefer the per-entity slab first. copystring → Q_malloc can stall
	 * indefinitely on a fragmented tip MEM1 heap during dense spawn
	 * (c2a5f hung at entity 716 func_wall with heap_free already ~8 KiB). */
	if( gc_kv_slab_used + size <= sizeof( gc_kv_slab ))
	{
		dst = (char *)( gc_kv_slab + gc_kv_slab_used );
		gc_kv_slab_used += size;
		memcpy( dst, s, size );
		return dst;
	}
	/* Never fall through to copystring under tip — it can hang rather than
	 * return NULL. Truncate into the remaining slab or drop the value. */
	{
		const size_t left = sizeof( gc_kv_slab ) - gc_kv_slab_used;

		Con_Reportf( "Xash3D GameCube: kv slab full need=%u left=%u — truncating\n",
			(unsigned)size, (unsigned)left );
		if( left >= 2 )
		{
			dst = (char *)( gc_kv_slab + gc_kv_slab_used );
			memcpy( dst, s, left - 1 );
			dst[left - 1] = '\0';
			gc_kv_slab_used = sizeof( gc_kv_slab );
			return dst;
		}
	}
	return "";
}

static qboolean SV_GCKeyValueIsSlab( const void *ptr )
{
	const uintptr_t p = (uintptr_t)ptr;
	const uintptr_t base = (uintptr_t)gc_kv_slab;
	return p >= base && p - base < sizeof( gc_kv_slab );
}
#else
#define SV_GCCopyKeyValue( s ) copystring( s )
#endif

// exports
#if XASH_WIN32
typedef void (__cdecl *LINK_ENTITY_FUNC)( entvars_t *pev );
#else
typedef void (*LINK_ENTITY_FUNC)( entvars_t *pev );
#endif
typedef void (DLLEXPORT *GIVEFNPTRSTODLL)( enginefuncs_t* engfuncs, globalvars_t *pGlobals );

static edict_t *SV_PEntityOfEntIndex( const int iEntIndex, const qboolean allentities )
{
	if( iEntIndex >= 0 && iEntIndex < GI->max_edicts )
	{
		edict_t *pEdict = SV_EdictNum( iEntIndex );
		qboolean player = allentities ? iEntIndex <= svs.maxclients : iEntIndex < svs.maxclients;

		if( !iEntIndex || FBitSet( host.features, ENGINE_QUAKE_COMPATIBLE ))
			return pEdict; // just get access to array

		if( SV_IsValidEdict( pEdict ) && pEdict->pvPrivateData )
			return pEdict;

		// g-cont: world and clients can be accessed even without private data
		if( SV_IsValidEdict( pEdict ) && player )
			return pEdict;
	}

	return NULL;
}


/*
=============
EntvarsDescription

entavrs table for FindEntityByString
=============
*/
static const TYPEDESCRIPTION gEntvarsDescription[] =
{
	DEFINE_ENTITY_FIELD( classname, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( globalname, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( model, FIELD_MODELNAME ),
	DEFINE_ENTITY_FIELD( viewmodel, FIELD_MODELNAME ),
	DEFINE_ENTITY_FIELD( weaponmodel, FIELD_MODELNAME ),
	DEFINE_ENTITY_FIELD( target, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( targetname, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( netname, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( message, FIELD_STRING ),
	DEFINE_ENTITY_FIELD( noise, FIELD_SOUNDNAME ),
	DEFINE_ENTITY_FIELD( noise1, FIELD_SOUNDNAME ),
	DEFINE_ENTITY_FIELD( noise2, FIELD_SOUNDNAME ),
	DEFINE_ENTITY_FIELD( noise3, FIELD_SOUNDNAME ),
};

/*
=============
SV_SysError

tell the game.dll about system error
=============
*/
void SV_SysError( const char *error_string )
{
	Log_Printf( "FATAL ERROR (shutting down): %s\n", error_string );

	if( svgame.hInstance != NULL )
		svgame.dllFuncs.pfnSys_Error( error_string );
}

/*
=============
SV_Serverinfo

get server infostring
=============
*/
char *SV_Serverinfo( void )
{
	return svs.serverinfo;
}

/*
=============
SV_AngleMod

do modulo on entity angles
=============
*/
static float SV_AngleMod( float ideal, float current, float speed )
{
	float	move;

	current = anglemod( current );

	if( current == ideal ) // already there?
		return current;

	move = ideal - current;

	if( ideal > current )
	{
		if( move >= 180 )
			move = move - 360;
	}
	else
	{
		if( move <= -180 )
			move = move + 360;
	}

	if( move > 0 )
	{
		if( move > speed )
			move = speed;
	}
	else
	{
		if( move < -speed )
			move = -speed;
	}

	return anglemod( current + move );
}

/*
=============
SV_SetMinMaxSize

update entity bounds, relink into world
=============
*/
void SV_SetMinMaxSize( edict_t *e, const float *mins, const float *maxs, qboolean relink )
{
	if( !SV_IsValidEdict( e ))
		return;

	for( int i = 0; i < 3; i++ )
	{
		if( mins[i] > maxs[i] )
		{
			Con_Printf( S_ERROR "%s[%i] has backwards mins/maxs\n", SV_ClassName( e ), NUM_FOR_EDICT( e ));
			if( relink ) SV_LinkEdict( e, false ); // just relink edict and exit
			return;
		}
	}

	VectorCopy( mins, e->v.mins );
	VectorCopy( maxs, e->v.maxs );
	VectorSubtract( maxs, mins, e->v.size );
	if( relink ) SV_LinkEdict( e, false );
}

/*
=============
SV_CopyTraceToGlobal

each trace will share their result into global state
=============
*/
void SV_CopyTraceToGlobal( trace_t *trace )
{
	svgame.globals->trace_allsolid = trace->allsolid;
	svgame.globals->trace_startsolid = trace->startsolid;
	svgame.globals->trace_fraction = trace->fraction;
	svgame.globals->trace_plane_dist = trace->plane.dist;
	svgame.globals->trace_inopen = trace->inopen;
	svgame.globals->trace_inwater = trace->inwater;
	VectorCopy( trace->endpos, svgame.globals->trace_endpos );
	VectorCopy( trace->plane.normal, svgame.globals->trace_plane_normal );
	svgame.globals->trace_hitgroup = trace->hitgroup;
	svgame.globals->trace_flags = 0; // g-cont: always reset config flags when trace is finished

	if( SV_IsValidEdict( trace->ent ))
		svgame.globals->trace_ent = trace->ent;
	else svgame.globals->trace_ent = svgame.edicts;
}

/*
==============
SV_SetModel
==============
*/
void GAME_EXPORT SV_SetModel( edict_t *ent, const char *modelname )
{
	char	name[MAX_QPATH];
	model_t	*mod;
	int	i = 1;

	if( !SV_IsValidEdict( ent ))
	{
		Con_Printf( S_WARN "%s: invalid entity %s\n", __func__, SV_ClassName( ent ));
		return;
	}

	if( !modelname || ((byte)modelname[0] ) <= ' ' )
	{
		Con_Printf( S_WARN "%s: null name\n", __func__ );
		return;
	}

#if XASH_GAMECUBE
	if( ( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmenuplaystart" ))
		&& modelname[0] != '*' )
		Con_Reportf( "Xash3D GameCube: SV_SetModel begin %s edict=%d\n",
			modelname, NUM_FOR_EDICT( ent ));
#endif

	if( *modelname == '\\' || *modelname == '/' )
		modelname++;

	Q_strncpy( name, modelname, sizeof( name ));
	COM_FixSlashes( name );

#if XASH_GAMECUBE
	/* Player MDL rebind after precache free OOMs/crashes during the New Game
	 * bootstrap/reconnect window. The client is still assembling its first
	 * complete frame here; attempting a studio load from this callback can
	 * race the map arena and crash before the world-ready handoff.
	 * Keep a default player hull without studio reload or world relink.
	 * Use the real precache slot (not world index 1) so entity frames do not
	 * treat the client as a brush model; clear dangling stub pointers.
	 * Normal gameplay model binding remains available after this handoff.
	 * Peer BBA PutInServer on listenserver hits the same OOM: retail
	 * models/player.mdl is ~4 MiB and FS_LoadFileFromArchive fails under tip
	 * MEM1 (dual IPC 20261107-091111) — never reach SignonReply 2. */
	if( ( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmenuplaystart" )
		|| Sys_CheckParm( "-gclistenserver" ) || Sys_CheckParm( "-gcconnect" )
		|| GC_MapLoadMemoryOpt() )
		&& !Q_stricmp( name, "models/player.mdl" ))
	{
		vec3_t mins = { -16.0f, -16.0f, -36.0f };
		vec3_t maxs = { 16.0f, 16.0f, 36.0f };
		int pi;
		int player_index = 0;

		Con_Reportf( "Xash3D GameCube: SV_SetModel player hull-only begin\n" );
		for( pi = 1; pi < MAX_MODELS && sv.model_precache[pi][0]; pi++ )
		{
			if( !Q_stricmp( sv.model_precache[pi], name ))
			{
				player_index = pi;
				break;
			}
		}
		if( !player_index )
			player_index = 1;

		ent->v.modelindex = player_index;
		ent->v.model = 0;
		if( player_index > 1
			&& ( !sv.models[player_index]
				|| sv.models[player_index]->needload == NL_UNREFERENCED
				|| !sv.models[player_index]->name[0]
				|| sv.models[player_index]->type != mod_studio ))
		{
			/* Freed stub / wrong type — never leave a dangling pointer for
			 * AddToFullPack / studio extradata during the first entity frame. */
			sv.models[player_index] = NULL;
		}
		VectorCopy( mins, ent->v.mins );
		VectorCopy( maxs, ent->v.maxs );
		VectorSubtract( maxs, mins, ent->v.size );
		Con_Reportf( "Xash3D GameCube: SV_SetModel player hull-only done index=%d\n",
			player_index );
		return;
	}

	/* G100/G102 lean weapon grant: studio Mod_ForName after changelevel hangs
	 * under MEM1. Bind empty hull without precache scans / MakeString.
	 * Lean -gcnewgame (no -gcfullphysics) hits the same hang on PutInServer
	 * crowbar grant — probe 20260807-013250 stalled at w_crowbar.mdl. */
	if( ( gc_lean_weapon_grant_active || Sys_CheckParm( "-gcchangelevel" )
		|| Sys_CheckParm( "-gclistenserver" ) || Sys_CheckParm( "-gcconnect" )
		|| ( Sys_CheckParm( "-gcmenuplaystart" ) && !Sys_CheckParm( "-gcfullphysics" ))
		|| ( Sys_CheckParm( "-gcnewgame" ) && !Sys_CheckParm( "-gcfullphysics" )))
		&& ( !Q_strnicmp( name, "models/w_", 9 )
			|| !Q_strnicmp( name, "models/v_", 9 )
			|| !Q_strnicmp( name, "models/p_", 9 )))
	{
		/* Do not use world model index 1 as a placeholder. The post-spawn
		 * link/full-pack path treats that as a brush model and can loop after
		 * the low-memory New Game player prime. Keep the weapon entity real but
		 * model-less until a later render-safe reload. */
		ent->v.modelindex = 0;
		ent->v.model = 0;
		ent->v.solid = SOLID_NOT;
		ent->v.movetype = MOVETYPE_NONE;
		VectorClear( ent->v.mins );
		VectorClear( ent->v.maxs );
		VectorClear( ent->v.size );
		Con_Reportf( "Xash3D GameCube: SV_SetModel weapon stub %s\n", name );
		return;
	}

	/* Dense Surface Tension maps (c2a5e) reclaim MEM1 mid-spawn then hang in
	 * Mod_ForName for env_explosion sprites (fexplo.spr edict=271, probe
	 * 20261104-132535). Bind empty — explosions are not needed for physics
	 * continuity / CHANGELEVEL_READY. */
	if( ( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcchangelevel" )
		|| Sys_CheckParm( "-gcmenuplaystart" ))
		&& !Q_strnicmp( name, "sprites/", 8 )
		&& Sys_CheckParm( "-gcfullphysics" ))
	{
		ent->v.modelindex = 0;
		ent->v.model = 0;
		VectorClear( ent->v.mins );
		VectorClear( ent->v.maxs );
		VectorClear( ent->v.size );
		Con_Reportf( "Xash3D GameCube: SV_SetModel sprite stub %s\n", name );
		return;
	}
#endif

#if XASH_GAMECUBE
	if( GC_MenuRunsServer() && !Q_stricmp( name, "models/scientist.mdl" ))
		Con_Reportf( "Xash3D GameCube: SV_SetModel index lookup begin edict=%d\n",
			NUM_FOR_EDICT( ent ));
#endif
	i = SV_ModelIndex( name );
#if XASH_GAMECUBE
	if( GC_MenuRunsServer() && !Q_stricmp( name, "models/scientist.mdl" ))
		Con_Reportf( "Xash3D GameCube: SV_SetModel index lookup done edict=%d index=%d\n",
			NUM_FOR_EDICT( ent ), i );
#endif
	if( i == 0 )
	{
		if( sv.state == ss_active )
			Con_Printf( S_ERROR "%s: failed to set model %s: world model cannot be changed\n", __func__, name );
		return;
	}

	if( !COM_StringEmptyOrNULL( name ))
	{
		ent->v.model = SV_MakeString( sv.model_precache[i] );
		ent->v.modelindex = i;
		mod = sv.models[i];
#if XASH_GAMECUBE
		/* Precache under memopt leaves .mdl slots as NL_NEEDS_LOADED stubs
		 * (type still mod_bad, cache.data NULL). Promote allowlisted meshes
		 * into studio BSS — never Mod_ForName/disc malloc under tip MEM1
		 * (w_9mmhandgun OOM after c1a1f cast was loaded). */
		if( GC_MapLoadMemoryOpt()
			&& name[0] && !Q_strnicmp( name, "models/", 7 )
			&& Q_stristr( name, ".mdl" )
			&& ( !mod || mod->needload == NL_UNREFERENCED || mod->needload == NL_NEEDS_LOADED
				|| !mod->name[0] || !mod->cache.data
				|| ( mod->type == mod_studio && !mod->cache.data )))
		{
			Con_Reportf( "Xash3D GameCube: SV_SetModel rebinding %s index=%d\n", name, i );
			/* PromoteStudioPath allowlists first — no disc malloc for gibs/w_*. */
			Mod_GCPromoteStudioPath( name );
			mod = Mod_FindName( name, false );
			sv.models[i] = mod;
			if( !Q_stricmp( name, "models/scientist.mdl" )
				|| !Q_stricmp( name, "models/zombie.mdl" )
				|| !Q_stricmp( name, "models/headcrab.mdl" )
				|| !Q_stricmp( name, "models/filecabinet.mdl" ))
				Con_Reportf( "Xash3D GameCube: SV_SetModel rebind done edict=%d mod=%p cache=%p\n",
					NUM_FOR_EDICT( ent ), mod, mod ? mod->cache.data : NULL );
		}
#endif
	}
	else
	{
		// model will be cleared
		ent->v.model = ent->v.modelindex = 0;
		mod = NULL;
	}

	// set the model size
	if( mod && mod->type != mod_studio )
		SV_SetMinMaxSize( ent, mod->mins, mod->maxs, true );
	else SV_SetMinMaxSize( ent, vec3_origin, vec3_origin, true );
#if XASH_GAMECUBE
	if( GC_MenuRunsServer() && !Q_stricmp( name, "models/scientist.mdl" ))
		Con_Reportf( "Xash3D GameCube: SV_SetModel done edict=%d index=%d type=%d\n",
			NUM_FOR_EDICT( ent ), i, mod ? mod->type : -1 );
#endif
}

/*
=============
SV_ConvertTrace

convert trace_t to TraceResult
=============
*/
static void SV_ConvertTrace( TraceResult *dst, trace_t *src )
{
	if( !src || !dst ) return;

	dst->fAllSolid = src->allsolid;
	dst->fStartSolid = src->startsolid;
	dst->fInOpen = src->inopen;
	dst->fInWater = src->inwater;
	dst->flFraction = src->fraction;
	VectorCopy( src->endpos, dst->vecEndPos );
	dst->flPlaneDist = src->plane.dist;
	VectorCopy( src->plane.normal, dst->vecPlaneNormal );
	dst->pHit = src->ent;
	dst->iHitgroup = src->hitgroup;

	// g-cont: always reset config flags when trace is finished
	svgame.globals->trace_flags = 0;
}

/*
=============
SV_CheckClientVisiblity

Check visibility through client camera, portal camera, etc
=============
*/
static qboolean SV_CheckClientVisiblity( sv_client_t *cl, const byte *mask )
{
	vec3_t	vieworg;
	mleaf_t	*leaf;

	if( !mask ) return true; // GoldSrc rules

	// Invasion issues: wrong camera position received in ENGINE_SET_PVS
	if( cl->pViewEntity )
		VectorCopy( cl->pViewEntity->v.origin, vieworg );
	else
		VectorCopy( cl->edict->v.origin, vieworg );

	leaf = Mod_PointInLeaf( vieworg, sv.worldmodel->nodes, sv.worldmodel );

	if( CHECKVISBIT( mask, leaf->cluster ))
		return true; // visible from player view or camera view

	// now check all the portal cameras
	for( int i = 0; i < cl->num_viewents; i++ )
	{
		edict_t	*view = cl->viewentity[i];

		if( !SV_IsValidEdict( view ))
			continue;

		VectorAdd( view->v.origin, view->v.view_ofs, vieworg );
		leaf = Mod_PointInLeaf( vieworg, sv.worldmodel->nodes, sv.worldmodel );

		if( CHECKVISBIT( mask, leaf->cluster ))
			return true; // visible from portal camera view
	}

	// not visible from any viewpoint
	return false;
}

/*
=================
SV_Multicast

Sends the contents of sv.multicast to a subset of the clients,
then clears sv.multicast.

MSG_INIT	write message into signon buffer
MSG_ONE	send to one client (ent can't be NULL)
MSG_ALL	same as broadcast (origin can be NULL)
MSG_PVS	send to clients potentially visible from org
MSG_PHS	send to clients potentially audible from org
=================
*/
#if XASH_GAMECUBE
/* Sound name for a precache index, for the client of a local map route
 * (which never receives the resource list). */
const char *SV_GCSoundPrecacheName( int index )
{
	if( !SV_Active() || index <= 0 || index >= MAX_SOUNDS )
		return NULL;
	return sv.sound_precache[index];
}
#endif

#if XASH_GAMECUBE
/*
=======================
SV_GCQueueLocalTempEnt

GameCube listen route: temp entities bound for the local client did not reach
its parser (fx diag TE=0 through a whole scripted shot while the game sent dozens
of bursts and tracers). Same process, same thread: hand them to the client
directly through a small queue it drains every frame (CL_GCDrainLocalTempEnts).
=======================
*/
static byte	gc_local_tent_data[4096];	/* drained every client frame; MEM1 is tight */
static sizebuf_t	gc_local_tent_buf;
static qboolean	gc_local_tent_init;
unsigned	gc_local_tent_queued, gc_local_tent_dropped;

static qboolean SV_GCQueueLocalTempEnt( sizebuf_t *multicast )
{
	const int bits = MSG_GetNumBitsWritten( multicast );

	if( !gc_local_tent_init )
	{
		MSG_Init( &gc_local_tent_buf, "GCLocalTempEnts", gc_local_tent_data, sizeof( gc_local_tent_data ));
		gc_local_tent_init = true;
	}
	if( MSG_GetNumBitsLeft( &gc_local_tent_buf ) <= bits + 8 )
	{
		gc_local_tent_dropped++;
		return true;	/* full this frame: drop it rather than send it the way that loses it */
	}
	MSG_WriteBits( &gc_local_tent_buf, MSG_GetData( multicast ), bits );
	gc_local_tent_queued++;
	return true;
}

/* The client side: copy out what was queued since the last call and empty the queue. */
int SV_GCTakeLocalTempEnts( byte *out, int size )
{
	int bytes;

	if( !gc_local_tent_init || !MSG_GetNumBitsWritten( &gc_local_tent_buf ))
		return 0;
	bytes = MSG_GetNumBytesWritten( &gc_local_tent_buf );
	if( bytes > size )
		bytes = 0;
	else
		memcpy( out, MSG_GetData( &gc_local_tent_buf ), bytes );
	MSG_Clear( &gc_local_tent_buf );
	return bytes;
}
#endif

static int SV_Multicast( int dest, const vec3_t origin, const edict_t *ent, qboolean usermessage, qboolean filter )
{
	byte		*mask = NULL;
	int		j, numclients = svs.maxclients;
	sv_client_t	*cl, *current = svs.clients;
	qboolean		reliable = false;
	qboolean		specproxy = false;
	int		numsends = 0;

	// some mods trying to send messages after SV_FinalMessage
	if( !svs.initialized || sv.state == ss_dead )
	{
		MSG_Clear( &sv.multicast );
		return 0;
	}

	switch( dest )
	{
	case MSG_INIT:
		if( sv.state == ss_loading )
		{
			// copy to signon buffer
			MSG_WriteBits( &sv.signon, MSG_GetData( &sv.multicast ), MSG_GetNumBitsWritten( &sv.multicast ));
			MSG_Clear( &sv.multicast );
			return 1;
		}
		// intentional fallthrough (in-game MSG_INIT it's a MSG_ALL reliable)
	case MSG_ALL:
		reliable = true;
		// intentional fallthrough
	case MSG_BROADCAST:
		// nothing to sort
		break;
	case MSG_PAS_R:
		reliable = true;
		// intentional fallthrough
	case MSG_PAS:
		if( origin == NULL ) return false;
		// NOTE: GoldSource not using PHS for singleplayer
		Mod_FatPVS( origin, FATPHS_RADIUS, fatphs, world.fatbytes, false, ( svs.maxclients == 1 ), true );
		mask = fatphs; // using the FatPVS like a PHS
		break;
	case MSG_PVS_R:
		reliable = true;
		// intentional fallthrough
	case MSG_PVS:
		if( origin == NULL ) return 0;
		mask = Mod_GetPVSForPoint( origin );
		break;
	case MSG_ONE:
		reliable = true;
		// intentional fallthrough
	case MSG_ONE_UNRELIABLE:
		if( !SV_IsValidEdict( ent )) return 0;
		j = NUM_FOR_EDICT( ent );
		if( j < 1 || j > numclients ) return 0;
		current = svs.clients + (j - 1);
		numclients = 1; // send to one
		break;
	case MSG_SPEC:
		specproxy = reliable = true;
		break;
	default:
		Host_Error( "%s: bad dest: %i\n", __func__, dest );
		return 0;
	}

#if XASH_GAMECUBE
	/* Scripted shots: why a temp entity does or does not reach a client. */
	{
		static int te_logs;

		if( te_logs < 24 && MSG_GetNumBytesWritten( &sv.multicast ) > 0
			&& MSG_GetData( &sv.multicast )[0] == svc_temp_entity )
		{
			sv_client_t *c = svs.clients;

			te_logs++;
			Con_Reportf( "Xash3D GameCube: temp entity multicast dest=%d clients=%d c0 state=%d local=%d fake=%d edict=%d\n",
				dest, numclients, c ? c->state : -1,
				c ? NET_IsLocalAddress( c->netchan.remote_address ) : -1,
				c ? FBitSet( c->flags, FCL_FAKECLIENT ) != 0 : -1, c && c->edict ? 1 : 0 );
		}
	}
#endif
	// send the data to all relevent clients (or once only)
	for( j = 0, cl = current; j < numclients; j++, cl++ )
	{
		if( cl->state == cs_free || cl->state == cs_zombie )
			continue;

		if( cl->state != cs_spawned && ( !reliable || usermessage ))
			continue;

		if( specproxy && !FBitSet( cl->flags, FCL_HLTV_PROXY ))
			continue;

		if( !cl->edict || FBitSet( cl->flags, FCL_FAKECLIENT ))
			continue;

		// reject step sounds while predicting is enabled
		// FIXME: make sure what this code doesn't cutoff something important!!!
		if( filter && cl == sv.current_client && FBitSet( sv.current_client->flags, FCL_PREDICT_MOVEMENT ))
			continue;

		if( SV_IsValidEdict( ent ) && !SV_CheckGroupTrace( ent, cl->edict ))
			continue;

		if( !SV_CheckClientVisiblity( cl, mask ))
			continue;

#if XASH_GAMECUBE
		if( !specproxy && !reliable && MSG_GetNumBytesWritten( &sv.multicast ) > 0
			&& MSG_GetData( &sv.multicast )[0] == svc_temp_entity
			&& NET_IsLocalAddress( cl->netchan.remote_address )
			&& SV_GCQueueLocalTempEnt( &sv.multicast ))
		{
			numsends++;
			continue;
		}
#endif
		if( specproxy ) MSG_WriteBits( &sv.spec_datagram, MSG_GetData( &sv.multicast ), MSG_GetNumBitsWritten( &sv.multicast ));
		else if( reliable ) MSG_WriteBits( &cl->netchan.message, MSG_GetData( &sv.multicast ), MSG_GetNumBitsWritten( &sv.multicast ));
		else MSG_WriteBits( &cl->datagram, MSG_GetData( &sv.multicast ), MSG_GetNumBitsWritten( &sv.multicast ));
		numsends++;
	}

	MSG_Clear( &sv.multicast );

	return numsends; // just for debug
}

/*
=======================
SV_GetReliableDatagram

Get shared reliable buffer
=======================
*/
static sizebuf_t *SV_GetReliableDatagram( void )
{
	return &sv.reliable_datagram;
}

/*
=======================
SV_RestoreCustomDecal

Let the user spawn decal in game code
=======================
*/
qboolean SV_RestoreCustomDecal( decallist_t *entry, edict_t *pEdict, qboolean adjacent )
{
	if( svgame.physFuncs.pfnRestoreDecal != NULL )
	{
		if( !pEdict ) pEdict = SV_EdictNum( entry->entityIndex );
		// true if decal was sucessfully restored at the game-side
		return svgame.physFuncs.pfnRestoreDecal( entry, pEdict, adjacent );
	}
	return false;
}

/*
=======================
SV_CreateDecal

NOTE: static decals only accepted when game is loading
=======================
*/
void SV_CreateDecal( sizebuf_t *msg, const float *origin, int decalIndex, int entityIndex, int modelIndex, int flags, float scale )
{
	if( msg == &sv.signon && sv.state != ss_loading )
		return;

	// this can happens if serialized map contain 4096 static decals...
	if( MSG_GetNumBytesLeft( msg ) < 20 )
	{
		sv.ignored_world_decals++;
		return;
	}

	// static decals are posters, it's always reliable
	MSG_BeginServerCmd( msg, svc_bspdecal );
	MSG_WriteVec3Coord( msg, origin );
	MSG_WriteWord( msg, decalIndex );
	MSG_WriteShort( msg, entityIndex );
	if( entityIndex > 0 )
		MSG_WriteWord( msg, modelIndex );
	MSG_WriteByte( msg, flags );
	MSG_WriteWord( msg, scale * 4096 );
}

/*
=======================
SV_CreateStaticEntity

NOTE: static entities only accepted when game is loading
=======================
*/
qboolean SV_CreateStaticEntity( sizebuf_t *msg, int index )
{
	entity_state_t	nullstate, *baseline;
	entity_state_t	*state;

	if( index >= ( MAX_STATIC_ENTITIES - 1 ))
	{
		if( !sv.static_ents_overflow )
		{
			Con_Printf( S_WARN "MAX_STATIC_ENTITIES limit exceeded (%d)\n", MAX_STATIC_ENTITIES );
			sv.static_ents_overflow = true;
		}

		sv.ignored_static_ents++; // continue overflowed entities
		return false;
	}

	// this can happens if serialized map contain too many static entities...
	if( MSG_GetNumBytesLeft( msg ) < 50 )
	{
		sv.ignored_static_ents++;
		return false;
	}

	state = &svs.static_entities[index]; // allocate a new one
	memset( &nullstate, 0, sizeof( nullstate ));
	baseline = &nullstate;

	// restore modelindex from modelname (already precached)
	state->modelindex = pfnModelIndex( SV_GetString( state->messagenum ));
	state->entityType = ENTITY_NORMAL; // select delta-encode
	state->number = 0;

	// trying to compress with previous delta's
	int offset = SV_FindBestBaseline( index, &baseline, state, NULL, false );

	MSG_BeginServerCmd( msg, svc_spawnstatic );
	MSG_WriteDeltaEntity( baseline, state, msg, true, DELTA_STATIC, sv.time, offset );

	return true;
}

/*
=================
SV_RestartStaticEnts

Write all the static ents into demo
=================
*/
void SV_RestartStaticEnts( void )
{
	// remove all the static entities on the client
	CL_ClearStaticEntities();

	// resend them again
	for( int i = 0; i < sv.num_static_entities; i++ )
		SV_CreateStaticEntity( &sv.reliable_datagram, i );
}

/*
=================
SV_StartMusic

=================
*/
static void SV_StartMusic( const char *curtrack, const char *looptrack, int position )
{
	MSG_BeginServerCmd( &sv.multicast, svc_stufftext );
	MSG_WriteStringf( &sv.multicast, "music \"%s\" \"%s\" %d\n", curtrack, looptrack, position );
	SV_Multicast( MSG_ALL, NULL, NULL, false, false );
}

/*
=================
SV_RestartAmbientSounds

Write ambient sounds into demo
=================
*/
void SV_RestartAmbientSounds( void )
{
	// TODO: we don't know sounds state on remote server
	// as it's used only for demos, maybe this could be implemented on client side?
#if !XASH_DEDICATED
	soundlist_t	soundInfo[256];
	string		curtrack, looptrack;
	int		nSounds;
	int		position;

	if( !SV_Active( ) || Host_IsDedicated( ))
		return;

	nSounds = S_GetCurrentStaticSounds( soundInfo, 256 );

	for( int i = 0; i < nSounds; i++ )
	{
		soundlist_t *si = &soundInfo[i];

		if( !si->looping || si->entnum == -1 )
			continue;

		S_StopSound( si->entnum, si->channel, si->name );
		SV_StartSound( SV_PEntityOfEntIndex( si->entnum, true ), CHAN_STATIC, si->name, si->volume, si->attenuation, 0, si->pitch );
	}

	// restart soundtrack
	if( S_StreamGetCurrentState( curtrack, sizeof( curtrack ), looptrack, sizeof( looptrack ), &position ))
	{
		SV_StartMusic( curtrack, looptrack, position );
	}
#endif // !XASH_DEDICATED
}

/*
=================
SV_RestartDecals

Write all the decals into demo
=================
*/
void SV_RestartDecals( void )
{
	// TODO: similar to SV_RestartAmbientSounds, this is only used for demo recording
	// and better be reimplemented on client side
#if !XASH_DEDICATED
	decallist_t	*list;
	sizebuf_t		*msg;
	int		numdecals;

	if( !SV_Active( ) || Host_IsDedicated( ))
		return;

	// g-cont. add space for studiodecals if present
	list = (decallist_t *)Z_Calloc( sizeof( decallist_t ) * MAX_RENDER_DECALS * 2 );

	numdecals = ref.dllFuncs.R_CreateDecalList( list );

	// remove decals from map for clean demo recording state (keep permanent)
	ref.dllFuncs.R_ClearAllDecals( false );

	// write decals into reliable datagram
	msg = SV_GetReliableDatagram();

	// restore decals and write them into network message
	for( int i = 0; i < numdecals; i++ )
	{
		decallist_t *entry = &list[i];

		// skip permanent decals - they're map data sent via svc_bspdecal on map load
		if( FBitSet( entry->flags, FDECAL_PERMANENT ))
			continue;

		int modelIndex = SV_PEntityOfEntIndex( entry->entityIndex, true )->v.modelindex;

		// game override
		if( SV_RestoreCustomDecal( entry, SV_PEntityOfEntIndex( entry->entityIndex, true ), false ))
			continue;

		int decalIndex = pfnDecalIndex( entry->name );

		// studiodecals will be restored at game-side
		if( !FBitSet( entry->flags, FDECAL_STUDIO ))
			SV_CreateDecal( msg, entry->position, decalIndex, entry->entityIndex, modelIndex, entry->flags, entry->scale );
	}

	Z_Free( list );
#endif // !XASH_DEDICATED
}

/*
==============
SV_BoxInPVS

check brush boxes in fat pvs
==============
*/
qboolean GAME_EXPORT SV_BoxInPVS( const vec3_t org, const vec3_t absmin, const vec3_t absmax )
{
	if( !Mod_BoxVisible( absmin, absmax, Mod_GetPVSForPoint( org )))
		return false;
	return true;
}

/*
=============
SV_ChangeLevel

Issue changing level
=============
*/
void SV_QueueChangeLevel( const char *level, const char *landname )
{
	uint	flags, smooth = false;
	char	mapname[MAX_QPATH];

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: QueueChangeLevel begin level=%s landmark=%s frame=%d\n",
		level ? level : "?", landname ? landname : "(none)", sv.framecount );
	/* G208: tram/landmark changelevel OOMs MEM1 (~194 KiB planes) and aborts
	 * G36 after Flipper walls already present. Hold on c0a0 unless the probe
	 * explicitly requested -gcchangelevel. */
	if( Sys_CheckParm( "-gcnewgame" ) && !Sys_CheckParm( "-gcchangelevel" )
		&& !SV_GCAutoCampaignActive( ))
	{
		static qboolean logged;
		if( !logged )
		{
			logged = true;
			Con_Reportf( "Xash3D GameCube: G208 skip changelevel to %s (hold Flipper map)\n",
				level ? level : "?" );
		}
		return;
	}
#endif

	// hold mapname to other place
	Q_strncpy( mapname, level, sizeof( mapname ));
	COM_StripExtension( mapname );
#if XASH_GAMECUBE
	{
		void GC_SetIntroChangelevelTarget( const char *map, const char *landmark, qboolean arm );

		GC_SetIntroChangelevelTarget( mapname, landname, false );
	}
#endif

	if( !COM_StringEmptyOrNULL( landname ))
		smooth = true;

	flags = SV_MapIsValid( mapname, landname );
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: QueueChangeLevel MapIsValid done flags=0x%x smooth=%d\n",
		flags, smooth ? 1 : 0 );
#endif

	if( FBitSet( flags, MAP_INVALID_VERSION ))
	{
		Con_Printf( S_ERROR "changelevel: %s is invalid or not supported\n", mapname );
		return;
	}

	if( !FBitSet( flags, MAP_IS_EXIST ))
	{
		Con_Printf( S_ERROR "changelevel: map %s doesn't exist\n", mapname );
		return;
	}

	if( smooth && !FBitSet( flags, MAP_HAS_LANDMARK ))
	{
		if( sv_validate_changelevel.value )
		{
			// NOTE: we find valid map but specified landmark it's doesn't exist
			// run simple changelevel like in q1, throw warning
			Con_Printf( S_WARN "changelevel: %s doesn't contain landmark [%s]. smooth transition was disabled\n", mapname, landname );
			smooth = false;
		}
	}

	if( svs.maxclients > 1 )
		smooth = false; // multiplayer doesn't support smooth transition

	if( smooth && !Q_stricmp( sv.name, level ))
	{
		Con_Printf( S_ERROR "can't changelevel with same map. Ignored.\n" );
		return;
	}

	// bad changelevel position invoke enables in one-way transition
	if( sv.framecount < 15 )
	{
		if( sv_validate_changelevel.value )
		{
			Con_Printf( S_WARN "an infinite changelevel was detected and will be disabled until a next save\\restore\n" );
			return; // lock with svs.spawncount here
		}
	}

	SV_SkipUpdates ();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: QueueChangeLevel calling COM_ChangeLevel map=%s smooth=%d\n",
		mapname, smooth ? 1 : 0 );
#endif

	// changelevel will be executed on a next frame
	if( smooth ) COM_ChangeLevel( mapname, landname, sv.background );	// Smoothed Half-Life changelevel
	else COM_ChangeLevel( mapname, NULL, sv.background );		// Classic Quake changlevel
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: QueueChangeLevel COM_ChangeLevel returned map=%s nextstate=%d\n",
		mapname, (int)GameState->nextstate );
#endif
}

/*
==============
SV_WriteEntityPatch

Create entity patch for selected map
==============
*/
void SV_WriteEntityPatch( const char *filename )
{
	int         lumpofs = 0, lumplen = 0;
	byte        buf[MAX_TOKEN] = { 0 }; // 1 kb
	string      bspfilename;
	dlump_t     entities;
	file_t      *f;
	fs_offset_t filelen;

	Q_snprintf( bspfilename, sizeof( bspfilename ), "maps/%s.bsp", filename );

	f = FS_Open( bspfilename, "rb", false );
	if( !f )
		return;

	filelen = FS_Read( f, buf, MAX_TOKEN );

	// check all the lumps and some other errors
	if( !Mod_TestBmodelLumps( f, bspfilename, buf, filelen, true, &entities ))
	{
		FS_Close( f );
		return;
	}

	lumpofs = entities.fileofs;
	lumplen = entities.filelen;

	if( lumplen >= 10 )
	{
		char	*entities = NULL;

		FS_Seek( f, lumpofs, SEEK_SET );
		entities = (char *)Z_Calloc( lumplen + 1 );
		FS_Read( f, entities, lumplen );
		FS_WriteFile( va( "maps/%s.ent", filename ), entities, lumplen );
		Con_Printf( "Write 'maps/%s.ent'\n", filename );
		Mem_Free( entities );
	}

	FS_Close( f );
}

/*
==============
SV_ReadEntityScript

pfnMapIsValid use this
==============
*/
#if XASH_GAMECUBE
static char *sv_gc_ents_borrowed;
#endif

static void SV_FreeEntityScript( char *ents )
{
#if XASH_GAMECUBE
	if( ents && ents == sv_gc_ents_borrowed )
	{
		extern void R_GCReleaseSurfaceCacheStore( const char *owner );
		sv_gc_ents_borrowed = NULL;
		R_GCReleaseSurfaceCacheStore( "entities" );
		return;
	}
#endif
	Mem_Free( ents );
}

static char *SV_ReadEntityScript( const char *filename, int *flags )
{
	string      bspfilename, entfilename;
	int         lumpofs = 0, lumplen = 0;
	byte        buf[MAX_TOKEN] = { 0 };
	char        *ents = NULL;
	dlump_t     entities;
	size_t      ft1, ft2;
	file_t      *f;
	fs_offset_t filelen;

	*flags = 0;

	Q_snprintf( bspfilename, sizeof( bspfilename ), "maps/%s.bsp", filename );

	f = FS_Open( bspfilename, "rb", false );
	if( !f )
		return NULL;

	SetBits( *flags, MAP_IS_EXIST );
	filelen = FS_Read( f, buf, sizeof( buf ));

	// check all the lumps and some other errors
	if( !Mod_TestBmodelLumps( f, bspfilename, buf, filelen, (host_developer.value) ? false : true, &entities ))
	{
		SetBits( *flags, MAP_INVALID_VERSION );
		FS_Close( f );
		return NULL;
	}

	// after call Mod_TestBmodelLumps we gurantee what map is valid
	lumpofs = entities.fileofs;
	lumplen = entities.filelen;

	// check for entfile too
	Q_snprintf( entfilename, sizeof( entfilename ), "maps/%s.ent", filename );

	// make sure what entity patch is newer than bsp
	ft1 = FS_FileTime( bspfilename, false );
	ft2 = FS_FileTime( entfilename, true );

	if( ft2 != -1 && ft1 < ft2 )
	{
		// grab .ent files only from gamedir
		ents = (char *)FS_LoadFile( entfilename, NULL, true );
	}

	// at least entities should contain "{ "classname" "worldspawn" }\0"
	// for correct spawn the level
	if( !ents && lumplen >= 32 )
	{
		FS_Seek( f, lumpofs, SEEK_SET );
#if XASH_GAMECUBE
		/* The 64 KiB entity text can fail on the fragmented heap at a
		 * changelevel. Validation is brief and the GX world does not use the
		 * soft surface cache, so borrow its store (the transition save takes
		 * it next anyway). DoD too: the 50 KB text failed at a level change
		 * with 93 KB of heap free (ceres soak run 7). */
#if XASH_DODGC_NETWORK
		if( true )
#else
		if( GC_MenuRunsServer())
#endif
		{
			extern byte *R_GCClaimSurfaceCacheStore( size_t *size, const char *owner );
			extern void R_GCReleaseSurfaceCacheStore( const char *owner );
			size_t store_size = 0;
			byte *store = R_GCClaimSurfaceCacheStore( &store_size, "entities" );

			if( store && store_size <= (size_t)lumplen )
			{
				R_GCReleaseSurfaceCacheStore( "entities" );
				store = NULL;
			}
			if( store )
			{
				memset( store, 0, lumplen + 1 );
				ents = (char *)store;
				sv_gc_ents_borrowed = ents;
			}
		}
		if( !ents )
#endif
		ents = Z_Calloc( lumplen + 1 );
#if XASH_GAMECUBE
		if( ents )
#endif
		FS_Read( f, ents, lumplen );
	}
	FS_Close( f ); // all done

	return ents;
}

/*
==============
SV_MapIsValid

Validate map
==============
*/
uint SV_MapIsValid( const char *filename, const char *landmark_name )
{
	uint	flags = 0;
	char	*pfile;
	char	*ents;

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: MapIsValid begin map=%s landmark=%s\n",
		filename ? filename : "?",
		COM_StringEmptyOrNULL( landmark_name ) ? "(none)" : landmark_name );
	/* G381: full entity-script Read+Z_Calloc hangs under MEM1 when changelevel
	 * validates the dest while the tram tip world is still resident
	 * (c0a0e→c1a0a MapIsValid begin, no further logs). Existence + lump test
	 * is enough for probe hops; trust -gclandmark when present. */
	if( Sys_CheckParm( "-gcchangelevel" ))
	{
		string	bspfilename;
		byte	buf[MAX_TOKEN];
		dlump_t	entities;
		file_t	*f;
		fs_offset_t filelen;

		Q_snprintf( bspfilename, sizeof( bspfilename ), "maps/%s.bsp", filename );
		f = FS_Open( bspfilename, "rb", false );
		if( !f )
		{
			Con_Reportf( "Xash3D GameCube: MapIsValid lean missing %s\n", bspfilename );
			return 0;
		}
		SetBits( flags, MAP_IS_EXIST );
		filelen = FS_Read( f, buf, sizeof( buf ));
		if( !Mod_TestBmodelLumps( f, bspfilename, buf, filelen,
				( host_developer.value ) ? false : true, &entities ))
		{
			SetBits( flags, MAP_INVALID_VERSION );
			FS_Close( f );
			Con_Reportf( "Xash3D GameCube: MapIsValid lean invalid %s\n", bspfilename );
			return flags;
		}
		FS_Close( f );
		if( !COM_StringEmptyOrNULL( landmark_name ))
			SetBits( flags, MAP_HAS_LANDMARK );
		Con_Reportf( "Xash3D GameCube: MapIsValid lean ready flags=0x%x\n", flags );
		return flags;
	}
#endif
	ents = SV_ReadEntityScript( filename, &flags );
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: MapIsValid ents=%s flags=0x%x\n",
		ents ? "ok" : "null", flags );
#endif

	if( ents )
	{
		qboolean	need_landmark;
		char	token[MAX_TOKEN];
		string	check_name;

		need_landmark = !COM_StringEmptyOrNULL( landmark_name );

		if( !need_landmark )
		{
			SV_FreeEntityScript( ents );
#if XASH_GAMECUBE
			Con_Reportf( "Xash3D GameCube: MapIsValid ready (no landmark) flags=0x%x\n", flags );
#endif
			return flags;
		}

		pfile = ents;

		while(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) != NULL )
		{
			if( !Q_strcmp( token, "targetname" ))
			{
				// check targetname for landmark entity
				pfile = COM_ParseFile( pfile, check_name, sizeof( check_name ));

				if( !Q_strcmp( landmark_name, check_name ))
				{
					// we found landmark, stop the parsing
					SetBits( flags, MAP_HAS_LANDMARK );
					break;
				}
			}
		}

		SV_FreeEntityScript( ents );
	}

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: MapIsValid ready flags=0x%x\n", flags );
#endif
	return flags;
}

/*
==============
SV_FreePrivateData

release private edict memory
==============
*/
static void GAME_EXPORT SV_FreePrivateData( edict_t *pEdict )
{
	if( !pEdict || !pEdict->pvPrivateData )
		return;

	// NOTE: new interface can be missing
	if( svgame.dllFuncs2.pfnOnFreeEntPrivateData != NULL )
		svgame.dllFuncs2.pfnOnFreeEntPrivateData( pEdict );

#if XASH_GAMECUBE
	if( pEdict->pvPrivateData == gc_player_private_fallback )
		; /* static New Game player fallback — never free() */
#if XASH_DODGC_NETWORK
	else if( pEdict->pvPrivateData == gc_nonessential_scratch )
		; /* shared scratch of a non-essential entity that got no block: never free() */
	else if( SV_GCBoxPrivFree( pEdict->pvPrivateData ))
		; /* fixed weapon box pool slot */
#endif
	else if( pEdict->pvPrivateData == gc_soundent_private_fallback )
	{
		gc_soundent_fallback_used = false;
		; /* static New Game CSoundEnt fallback — never free() */
	}
	else if( SV_GCPrivateDataIsSlab( pEdict->pvPrivateData ))
	{
		const int edict_index = NUM_FOR_EDICT( pEdict );
		const size_t size = edict_index >= 0 && edict_index < MAX_EDICTS
			? gc_ent_priv_slab_size[edict_index] : 0;
		if( size )
			SV_GCPrivateSlabFree( pEdict->pvPrivateData, size );
		if( edict_index >= 0 && edict_index < MAX_EDICTS )
			gc_ent_priv_slab_size[edict_index] = 0;
		/* Slab blocks never pass to Mem_Free/free. */
	}
	else if( SV_GCPrivateDataIsOverflow( pEdict->pvPrivateData ))
	{
		const int edict_index = NUM_FOR_EDICT( pEdict );
		const size_t size = edict_index >= 0 && edict_index < MAX_EDICTS
			? gc_ent_priv_slab_size[edict_index] : 0;
		if( size ) SV_GCPrivateOverflowFree( pEdict->pvPrivateData, size );
		if( edict_index >= 0 && edict_index < MAX_EDICTS )
			gc_ent_priv_slab_size[edict_index] = 0;
	}
	else if( Mem_IsAllocatedExt( svgame.mempool, pEdict->pvPrivateData ))
		Mem_Free( pEdict->pvPrivateData );
	else if( Sys_CheckParm( "-gcmap" ) || Sys_CheckParm( "-gcnewgame" ) || GC_MapLoadMemoryOpt() )
		free( pEdict->pvPrivateData );
#else
	if( Mem_IsAllocatedExt( svgame.mempool, pEdict->pvPrivateData ))
		Mem_Free( pEdict->pvPrivateData );
#endif

	pEdict->pvPrivateData = NULL;
}

/*
==============
SV_InitEdict

clear edict for reuse
==============
*/
void SV_InitEdict( edict_t *pEdict )
{
	Assert( pEdict != NULL );

	SV_FreePrivateData( pEdict );
	memset( &pEdict->v, 0, sizeof( entvars_t ));
	pEdict->v.pContainingEntity = pEdict;
	pEdict->v.controller[0] = 0x7F;
	pEdict->v.controller[1] = 0x7F;
	pEdict->v.controller[2] = 0x7F;
	pEdict->v.controller[3] = 0x7F;
	pEdict->free = false;
}

/*
==============
SV_FreeEdict

unlink edict from world and free it
==============
*/
void SV_FreeEdict( edict_t *pEdict )
{
	Assert( pEdict != NULL );
	if( pEdict->free ) return;

	// unlink from world
	SV_UnlinkEdict( pEdict );

	SV_FreePrivateData( pEdict );

	// mark edict as freed
	pEdict->freetime = sv.time;
	pEdict->serialnumber++; // invalidate EHANDLE's
	pEdict->v.solid = SOLID_NOT;
	pEdict->v.flags = 0;
	pEdict->v.model = 0;
	pEdict->v.takedamage = 0;
	pEdict->v.modelindex = 0;
	pEdict->v.nextthink = -1;
	pEdict->v.colormap = 0;
	pEdict->v.frame = 0;
	pEdict->v.scale = 0;
	pEdict->v.gravity = 0;
	pEdict->v.skin = 0;

	VectorClear( pEdict->v.angles );
	VectorClear( pEdict->v.origin );
	pEdict->free = true;
}

/*
==============
SV_AllocEdict

allocate new or reuse existing
==============
*/
edict_t *GAME_EXPORT SV_AllocEdict( void )
{
	edict_t	*e;
	int	i;
	for( i = svs.maxclients + 1; i < svgame.numEntities; i++ )
	{
		e = SV_EdictNum( i );
		// the first couple seconds of server time can involve a lot of
		// freeing and allocating, so relax the replacement policy
		if( e->free && ( e->freetime < 2.0f || ( sv.time - e->freetime ) > 0.5f ))
		{
			SV_InitEdict( e );
			return e;
		}
	}

	if( i >= GI->max_edicts )
	{
#if XASH_GAMECUBE
		/* The table is full but edicts freed in the last half second are
		 * waiting out the reuse delay: take the oldest of them rather than
		 * hand the game NULL, which a GetClassPtr/CREATE_NAMED_ENTITY caller
		 * dereferences (a scripted film cast replaced shot to shot froze
		 * Dolphin here). The delay only spares a client interpolating a
		 * just-removed entity, a glitch of one frame at worst. */
		{
			edict_t *oldest = NULL;
			int j;

			for( j = svs.maxclients + 1; j < svgame.numEntities; j++ )
			{
				edict_t *f = SV_EdictNum( j );

				if( f && f->free && ( !oldest || f->freetime < oldest->freetime ))
					oldest = f;
			}
			if( oldest )
			{
				static int early_logs;

				if( early_logs < 4 )
				{
					early_logs++;
					Con_Reportf( "Xash3D GameCube: edicts full (%d), reusing one freed %.2f s ago\n",
						GI->max_edicts, sv.time - oldest->freetime );
				}
				SV_InitEdict( oldest );
				return oldest;
			}
		}
		/* CapFaces Flipper: tip edict BSS stays at 460. Dense DoD maps
		 * (caen ~621 ents) soft-skip decorative classes instead of FATAL —
		 * pack owns world draw; remaining slots keep players/triggers. */
		if( Sys_CheckParm( "-gcworldrender" ))
		{
			static int gc_tip_logs;

			if( gc_tip_logs++ < 4 )
				Con_Reportf( "Xash3D GameCube: CapFaces edict tip (%d) — soft-skip further spawns\n",
					GI->max_edicts );
			return NULL;
		}
#endif
		Host_Error( "%s: no free edicts (max is %d)\n", __func__, GI->max_edicts );
		return NULL;
	}

	svgame.numEntities++;
	e = SV_EdictNum( i );
	if( !e )
	{
		Host_Error( "%s: bad edict index %d\n", __func__, i );
		return NULL;
	}
	SV_InitEdict( e );

	return e;
}

/*
==============
SV_GetEntityClass

get pointer for entity class
==============
*/
static LINK_ENTITY_FUNC SV_GetEntityClass( const char *pszClassName )
{
	// allocate edict private memory (passed by dlls)
	return (LINK_ENTITY_FUNC)COM_GetProcAddress( svgame.hInstance, pszClassName );
}

#if XASH_GAMECUBE && XASH_DODGC_NETWORK
#define GC_EDICT_ESSENTIAL_RESERVE 16
/* True when fewer than GC_EDICT_ESSENTIAL_RESERVE edicts are free: no free slot below the tip and the free ones already counted. */
static qboolean SV_GCNamedSpawnBlocked( void )
{
	int i, used = 0;

	for( i = 0; i < svgame.numEntities; i++ )
		if( !svgame.edicts[i].free )
			used++;
	return GI->max_edicts - used <= GC_EDICT_ESSENTIAL_RESERVE;
}
#endif

/*
==============
SV_AllocPrivateData

allocate private data for a given edict

if customentity is NULL, no "custom" entity EXPORT is being done
if customentity is not NULL, will be set to true if "custom" export
was used to create this entity
==============
*/
static edict_t* SV_AllocPrivateData( edict_t *ent, string_t className, qboolean *customentity )
{
	const char	*pszClassName;
	LINK_ENTITY_FUNC	SpawnEdict;

	pszClassName = SV_GetString( className );

	if( customentity )
		*customentity = false;

	if( !ent )
	{
		// allocate a new one
#if XASH_GAMECUBE && XASH_DODGC_NETWORK
		/* The last few edicts belong to what the game cannot do without: a spawning player's loadout (crowbar, sidearm, primary, grenades),
		 * objectives, and rockets and grenades made through GetClassPtr (no name here, cannot take a NULL). Only the cosmetic or droppable
		 * classes (weapon boxes, gibs, sparks, effects: SV_GCNonEssentialClass) stop short of them. */
		if( !ent && svgame.numEntities > svs.maxclients && SV_GCNonEssentialClass( pszClassName ) && SV_GCNamedSpawnBlocked())
		{
			static int gc_reserve_logs;

			if( gc_reserve_logs++ < 4 )
				Con_Reportf( S_WARN "Xash3D GameCube: edict reserve: \"%s\" not created (%d so far)\n", pszClassName, gc_reserve_logs );
			return NULL;
		}
#endif
		ent = SV_AllocEdict();
#if XASH_GAMECUBE
		/* No free edict (the 460 tip): the caller gets NULL and carries on. Writing the classname through the NULL edict was a data
		 * fault (DAR 0x288) that froze every crowded match at the cap: CEnvExplosion::Use, a dying player's weapon box, a grenade... */
		if( !ent )
		{
			static int gc_noedict_logs;

			if( gc_noedict_logs++ < 8 )
				Con_Reportf( S_WARN "Xash3D GameCube: no free edict for \"%s\" (%d so far), not created\n", pszClassName, gc_noedict_logs );
			return NULL;
		}
#endif
	}
	else if( ent->free )
	{
		SV_InitEdict( ent ); // re-init edict
	}

	ent->v.classname = className;
	ent->v.pContainingEntity = ent; // re-link

	// allocate edict private memory (passed by dlls)
	SpawnEdict = SV_GetEntityClass( pszClassName );

	if( !SpawnEdict )
	{
		// attempt to create custom entity (Xash3D extension)
		if( svgame.physFuncs.SV_CreateEntity && svgame.physFuncs.SV_CreateEntity( ent, pszClassName ) != -1 )
			return ent;

		if( customentity )
		{
			SpawnEdict = SV_GetEntityClass( "custom" );
			*customentity = SpawnEdict != NULL;
		}

		if( !SpawnEdict )
		{
			Con_Printf( S_ERROR "No spawn function for \"%s\"\n", pszClassName );

			// free entity immediately
			SV_FreeEdict( ent );

			return NULL;
		}
	}

	SpawnEdict( &ent->v );

#if XASH_GAMECUBE && XASH_DODGC_NETWORK
	if( ent->pvPrivateData && SV_GCIsNonEssentialScratch( ent->pvPrivateData ))
	{
		if( gc_nonessential_drops++ < 3 )
			Con_Reportf( S_WARN "Xash3D GameCube: no private block for %s (heap_free=%s), edict %d freed again (%d so far)\n",
				pszClassName, Q_memprint( GC_MemHeapFreeBytes() ), NUM_FOR_EDICT( ent ), gc_nonessential_drops );
		ent->pvPrivateData = NULL;	/* skip the game's free callback: the object lived in the shared scratch */
		SV_FreeEdict( ent );
		return NULL;
	}
#endif
#if XASH_GAMECUBE
	/* Tip MEM1: brush furniture / pickups can miss a private block without
	 * ending the whole map. Boss/combat NPCs still abort after reclaim. */
	if( ( GC_MapLoadMemoryOpt() || Sys_CheckParm( "-gcmap" ) || Sys_CheckParm( "-gcnewgame" )
			|| Sys_CheckParm( "-gcworldrender" ))
		&& !ent->pvPrivateData )
	{
		const char *cn = pszClassName ? pszClassName : "";
		/* Keep visible props/models when tip still has room — full-map CapFaces
		 * listen wants env_model / misc_prop / doors in the draw list. */
		const qboolean keep_visible_prop =
			!Q_stricmp( cn, "env_model" )
			|| !Q_stricmp( cn, "misc_prop" )
			|| !Q_stricmp( cn, "dod_object" )
			|| !Q_strnicmp( cn, "prop_", 5 )
			|| !Q_strnicmp( cn, "func_door", 9 )
			|| !Q_strnicmp( cn, "func_button", 11 )
			|| !Q_strnicmp( cn, "func_rotating", 13 )
			|| !Q_strnicmp( cn, "func_train", 10 )
			|| !Q_strnicmp( cn, "func_tracktrain", 15 );
		const qboolean tip_ok = GC_MemHeapFreeBytes() >= ( 24u * 1024u );
		const qboolean skippable = !keep_visible_prop
			&& ( !Q_strnicmp( cn, "func_", 5 )
			|| !Q_strnicmp( cn, "env_", 4 )
			|| !Q_strnicmp( cn, "light", 5 )
			|| !Q_strnicmp( cn, "info_", 5 )
			|| !Q_strnicmp( cn, "ambient_", 8 )
			|| !Q_strnicmp( cn, "multi_", 6 )
			|| !Q_strnicmp( cn, "trigger_", 8 )
			|| !Q_strnicmp( cn, "path_", 5 )
			|| !Q_strnicmp( cn, "speaker", 7 )
			|| !Q_strnicmp( cn, "item_", 5 )
			|| !Q_strnicmp( cn, "weapon", 6 )
			|| !Q_strnicmp( cn, "ammo_", 5 )
			|| !Q_strnicmp( cn, "xen_", 4 )
			|| !Q_strnicmp( cn, "cycler", 6 )
			|| !Q_strnicmp( cn, "scripted_", 9 )
			|| !Q_strnicmp( cn, "aiscripted_", 11 )
			|| !Q_strnicmp( cn, "monstermaker", 12 )
			|| !Q_strnicmp( cn, "gibshooter", 10 )
			|| !Q_strnicmp( cn, "spark_shower", 12 )
			|| !Q_stricmp( cn, "monster_hevsuit_dead" )
			|| !Q_stricmp( cn, "monster_generic" ));

		if( skippable || ( keep_visible_prop && !tip_ok ))
		{
			Con_Reportf( S_WARN "Xash3D GameCube: private-data miss %s — skipping entity\n", cn );
			SV_FreeEdict( ent );
			return NULL;
		}

		/* One reclaim pass before aborting a combat NPC — HUD/menu slabs and
		 * decode scratch often still own the tip after G326 client ensure. */
		Image_GCPurgeDecodeScratch();
		R_GCTrimTextureMips();
		R_GXReleaseHudPoolForMapLoad();
		Con_Reportf( S_ERROR "Xash3D GameCube: private-data miss critical %s (heap_free=%s)\n",
			cn, Q_memprint( GC_MemHeapFreeBytes() ));
		SV_FreeEdict( ent );
		/* Short fatal text — soft panel wraps ~25 cols and was hiding the classname. */
		Host_Error( "private-data OOM: %s\n", pszClassName );
		return NULL;
	}
#endif

	return ent;
}

/*
==============
SV_CreateNamedEntity

create specified entity, alloc private data
==============
*/
edict_t* SV_CreateNamedEntity( edict_t *ent, string_t className )
{
	return SV_AllocPrivateData( ent, className, NULL );
}

/*
==============
SV_FreeEdicts

release all the edicts from server
==============
*/
void SV_FreeEdicts( void )
{
	for( int i = 0; i < svgame.numEntities; i++ )
	{
		edict_t *ent = SV_EdictNum( i );
		if( ent->free ) continue;
		SV_FreeEdict( ent );
	}
#if XASH_GAMECUBE
	/* Only after game-DLL destructors have finished may the world arena be
	 * discarded or reused for the next BSP. */
	if( gc_ent_priv_overflow_used )
		Con_Reportf( S_WARN "Xash3D GameCube: entity overflow still has %u live bytes after edict cleanup\n",
			(unsigned)gc_ent_priv_overflow_used );
	else
	{
		if( gc_ent_priv_overflow_from_tip && gc_ent_priv_overflow )
			free( gc_ent_priv_overflow );
		gc_ent_priv_overflow = NULL;
		gc_ent_priv_overflow_from_tip = false;
		gc_ent_priv_overflow_capacity = 0;
	}
#endif
}

/*
==============
SV_PlaybackReliableEvent

reliable event is must be delivered always
==============
*/
static void SV_PlaybackReliableEvent( sizebuf_t *msg, word eventindex, float delay, event_args_t *args )
{
	event_args_t nullargs;

	memset( &nullargs, 0, sizeof( nullargs ));

	MSG_BeginServerCmd( msg, svc_event_reliable );

	// send event index
	MSG_WriteUBitLong( msg, eventindex, MAX_EVENT_BITS );

	if( delay )
	{
		// send event delay
		MSG_WriteOneBit( msg, 1 );
		MSG_WriteWord( msg, ( delay * 100.0f ));
	}
	else MSG_WriteOneBit( msg, 0 );

	// reliable events not use delta-compression just null-compression
	MSG_WriteDeltaEvent( msg, &nullargs, args );
}

/*
==============
SV_ClassName

template to get edict classname
==============
*/
const char *SV_ClassName( const edict_t *e )
{
	if( !e ) return "(null)";
	if( e->free ) return "freed";
	return SV_GetString( e->v.classname );
}

/*
==============
SV_IsValidCmd

command validation
==============
*/
static qboolean SV_IsValidCmd( const char *pCmd )
{
	size_t	len = Q_strlen( pCmd );

	// valid commands all have a ';' or newline '\n' as their last character
	if( len && ( pCmd[len-1] == '\n' || pCmd[len-1] == ';' ))
		return true;
	return false;
}

/*
==============
SV_ClientFromEdict

get edict that attached to the client structure
==============
*/
sv_client_t *SV_ClientFromEdict( const edict_t *pEdict, qboolean spawned_only )
{
	int	i;

	if( !SV_IsValidEdict( pEdict ))
		return NULL;

	i = NUM_FOR_EDICT( pEdict ) - 1;

	if( i < 0 || i >= svs.maxclients )
		return NULL;

	if( spawned_only )
	{
		if( svs.clients[i].state != cs_spawned )
			return NULL;
	}

	return (svs.clients + i);
}

/*
===============================================================================

	Game Builtin Functions

===============================================================================
*/
/*
=========
pfnPrecacheModel

=========
*/
static int GAME_EXPORT pfnPrecacheModel( const char *s )
{
	qboolean	optional = false;
	int	i;

	if( COM_StringEmptyOrNULL( s ))
	{
		// GoldSrc does Host_Error here, we are returning world as that's safe and doesn't break existing Xash games
		Con_Printf( S_WARN "%s: NULL pointer or empty string as model name, returning world...\n", __func__ );
		return 0;
	}

	if( *s == '!' )
	{
		optional = true;
		s++;
	}

#if XASH_GAMECUBE
	/* G102: weapon Precache() walks Mod_ForName under MEM1 after changelevel.
	 * Reserve a stub index without loading studio data during lean grant. */
	if( gc_lean_weapon_grant_active
		&& ( !Q_strnicmp( s, "models/", 7 )
			|| !Q_strnicmp( s, "sprites/", 8 )))
	{
		i = SV_ModelIndex( s );
		if( i <= 0 )
			i = 1;
		Con_Reportf( "Xash3D GameCube: pfnPrecacheModel grant stub %s -> %d\n", s, i );
		return i;
	}
#endif

	if(( i = SV_ModelIndex( s )) == 0 )
		return 0;

	sv.models[i] = Mod_ForName( sv.model_precache[i], false, true );

	if( !optional )
		SetBits( sv.model_precache_flags[i], RES_FATALIFMISSING );

	return i;
}

/*
=================
pfnModelIndex

=================
*/
static int GAME_EXPORT pfnModelIndex( const char *m )
{
	char	name[MAX_QPATH];

	if( COM_StringEmptyOrNULL( m ))
		return 0;

	if( *m == '\\' || *m == '/' ) m++;
	Q_strncpy( name, m, sizeof( name ));
	COM_FixSlashes( name );

	for( int i = 1; i < MAX_MODELS && sv.model_precache[i][0]; i++ )
	{
		if( !Q_stricmp( sv.model_precache[i], name ))
			return i;
	}

	Con_Printf( S_ERROR "Cannot get index for model %s: not precached\n", name );
	return 0;
}

/*
=================
pfnModelFrames

=================
*/
static int GAME_EXPORT pfnModelFrames( int modelIndex )
{
	model_t	*pmodel = SV_ModelHandle( modelIndex );

	if( pmodel != NULL )
		return pmodel->numframes;
	return 1;
}

/*
=================
pfnSetSize

=================
*/
static void GAME_EXPORT pfnSetSize( edict_t *e, const float *rgflMin, const float *rgflMax )
{
	if( !SV_IsValidEdict( e ))
		return;

	SV_SetMinMaxSize( e, rgflMin, rgflMax, true );
}

/*
=================
pfnChangeLevel

=================
*/
static void GAME_EXPORT pfnChangeLevel( const char *level, const char *landmark )
{
	static uint	last_spawncount = 0;
	char		landname[MAX_QPATH];
	char		*text;

	if( COM_StringEmptyOrNULL( level ) || sv.state != ss_active )
		return; // ???

	// make sure we don't issue two changelevels
	if( svs.spawncount == last_spawncount )
		return;
	last_spawncount = svs.spawncount;
	landname[0] ='\0';

#ifdef HACKS_RELATED_HLMODS
	// g-cont. some level-designers wrote landmark name with space
	// and Cmd_TokenizeString separating all the after space as next argument
	// emulate this bug for compatibility
	if( !COM_StringEmptyOrNULL( landmark ))
	{
		text = (char *)landname;
		while( *landmark && ((byte)*landmark) != ' ' )
			*text++ = *landmark++;
		*text = '\0';
	}
#else
	Q_strncpy( landname, landmark, sizeof( landname ));
#endif
	SV_QueueChangeLevel( level, landname );
}

/*
=================
pfnGetSpawnParms

OBSOLETE, UNUSED
=================
*/
static void GAME_EXPORT pfnGetSpawnParms( edict_t *ent )
{
}

/*
=================
pfnSaveSpawnParms

OBSOLETE, UNUSED
=================
*/
static void GAME_EXPORT pfnSaveSpawnParms( edict_t *ent )
{
}

/*
=================
pfnVecToYaw

=================
*/
static float GAME_EXPORT pfnVecToYaw( const float *rgflVector )
{
	return SV_VecToYaw( rgflVector );
}

/*
=================
pfnMoveToOrigin

=================
*/
static void GAME_EXPORT pfnMoveToOrigin( edict_t *ent, const float *pflGoal, float dist, int iMoveType )
{
	if( !pflGoal || !SV_IsValidEdict( ent ))
		return;

	SV_MoveToOrigin( ent, pflGoal, dist, iMoveType );
}

/*
==============
pfnChangeYaw

==============
*/
static void GAME_EXPORT pfnChangeYaw( edict_t* ent )
{
	if( !SV_IsValidEdict( ent ))
		return;

	ent->v.angles[YAW] = SV_AngleMod( ent->v.ideal_yaw, ent->v.angles[YAW], ent->v.yaw_speed );
}

/*
==============
pfnChangePitch

==============
*/
static void GAME_EXPORT pfnChangePitch( edict_t* ent )
{
	if( !SV_IsValidEdict( ent ))
		return;

	ent->v.angles[PITCH] = SV_AngleMod( ent->v.idealpitch, ent->v.angles[PITCH], ent->v.pitch_speed );
}

#if XASH_GAMECUBE
/* Lazy map logic (sv_gc_lazy_logic 1, default 0): relays, retargeters, info_targets and targeted ambient sounds that the
 * parity budget skips are remembered by their lump text position and spawned the first time something looks them up by
 * targetname (sv_lazy_logic.c); the game DLL's own code then handles them as if they had been spawned at load. */
static qboolean SV_ParseEdict( char **pfile, edict_t *ent, int entity_index );
static qboolean gc_lazy_active;
static int gc_lazy_logs, gc_lazy_fail_logs, gc_lazy_fail_seen;

static qboolean SV_GCLazyLogicCvar( void )
{
	convar_t *cv = Cvar_FindVar( "sv_gc_lazy_logic" );	/* not Cvar_Get: that would reset the disc cfg's FCVAR_TEMPORARY value */

	return cv && cv->value != 0.0f;
}

static qboolean SV_GCLazyEligibleClass( const char *classname )
{
	return !Q_strcmp( classname, "trigger_relay" ) || !Q_strcmp( classname, "trigger_changetarget" )
		|| !Q_strcmp( classname, "info_target" ) || !Q_strcmp( classname, "ambient_generic" )
		/* Named effects: explosion sprites, shakes and shooters that a relay or a mortar chain triggers. Their Spawn
		 * precaches its model late (SV_ModelIndex sends it to the client), and they cost an edict only while they play.
		 * Lights stay out: a named light's Spawn sets its starting light style, which has to happen at load. */
		|| !Q_strcmp( classname, "env_sprite" ) || !Q_strcmp( classname, "env_shake" ) || !Q_strcmp( classname, "env_shooter" )
		|| !Q_strcmp( classname, "env_explosion" );
}

/* The targetname inside one entity block of the lump (text positioned just after its '{'). */
static qboolean SV_GCLazyBlockTargetname( const char *text, char *out, size_t size )
{
	char key[128], value[256];

	out[0] = '\0';
	while(( text = COM_ParseFile( text, key, sizeof( key ))) != NULL )
	{
		if( key[0] == '}' )
			break;
		if(( text = COM_ParseFile( text, value, sizeof( value ))) == NULL )
			break;
		if( !Q_strcmp( key, "targetname" ))
		{
			Q_strncpy( out, value, size );
			return true;
		}
	}
	return false;
}

typedef struct { const char *name; } sv_lazy_ctx_t;

/* Spawned lazily, by class (the report and the tick print them). */
static int gc_lazy_class_spawned[8];
static const char *const gc_lazy_class_names[8] = { "trigger_relay", "trigger_changetarget", "info_target", "ambient_generic",
	"env_sprite", "env_shake", "env_shooter", "env_explosion" };

static int SV_GCLazySpawn( void *ctx, uint32_t ofs, uint32_t len )
{
	const sv_lazy_ctx_t *lc = (const sv_lazy_ctx_t *)ctx;
	const char *base = sv.worldmodel ? sv.worldmodel->entities : NULL;
	char tname[64], *p;
	edict_t *ent;
	int r;

	( void )len;
	if( !base || GC_MemHeapFreeBytes() < 4u * 1024u )
		return -1;
	SV_GCLazyBlockTargetname( base + ofs, tname, sizeof( tname ));
	if( Q_strcmp( tname, lc->name ))
		return 0;	/* hash collision: another name */
	ent = SV_AllocEdict();
	if( !ent )
		return -1;
	p = (char *)base + ofs;
	if( !SV_ParseEdict( &p, ent, -1 ) || !SV_IsValidEdict( ent ))
	{
		if( ent && !ent->free )
			SV_FreeEdict( ent );
		return -1;
	}
	LazyLogic_NoteEdict( ofs, NUM_FOR_EDICT( ent ));
	{
		const char *cn = SV_ClassName( ent );
		int ci;

		for( ci = 0; cn && ci < 8; ci++ )
			if( !Q_strcmp( cn, gc_lazy_class_names[ci] ))
			{
				gc_lazy_class_spawned[ci]++;
				break;
			}
	}
	r = svgame.dllFuncs.pfnSpawn( ent );
	if( r == -1 && !FBitSet( ent->v.flags, FL_KILLME ))
	{
		SV_FreeEdict( ent );
		return 1;	/* the game rejected it, exactly as it would have at load */
	}
	return 1;
}

/* sv_gc_lazy_log 1: every lazy spawn and failure is logged (the default logs the first 24 spawns). */
static qboolean SV_GCLazyLogAll( void )
{
	convar_t *cv = Cvar_FindVar( "sv_gc_lazy_log" );

	return cv && cv->value != 0.0f;
}

/* Where the lazy table stands: totals, and with detail one line per entry (class, targetname, edict and whether that edict
 * is still alive: a fire-once relay frees itself, exactly as it would have after spawning at load). */
static void SV_GCLazyReport( const char *stage, qboolean detail )
{
	const char *base = sv.worldmodel ? sv.worldmodel->entities : NULL;
	int i, spawned, edict;
	uint32_t ofs, len;

	if( !LazyLogic_Total())
		return;
	Con_Reportf( "Xash3D GameCube: lazy logic %s: %d deferred, %d spawned, %d pending, %d spawn failures, %d dropped (table full), game time %.1f; spawned by class: relay %d changetarget %d info_target %d ambient %d sprite %d shake %d shooter %d explosion %d\n",
		stage, LazyLogic_Total(), LazyLogic_Spawned(), LazyLogic_Pending(), LazyLogic_Failed(), LazyLogic_Dropped(), sv.time,
		gc_lazy_class_spawned[0], gc_lazy_class_spawned[1], gc_lazy_class_spawned[2], gc_lazy_class_spawned[3],
		gc_lazy_class_spawned[4], gc_lazy_class_spawned[5], gc_lazy_class_spawned[6], gc_lazy_class_spawned[7] );
	for( i = 0; detail && base && LazyLogic_Entry( i, &ofs, &len, &spawned, &edict ); i++ )
	{
		char key[64], value[128], cls[48] = "?", tn[48] = "?";
		const char *text = base + ofs;

		while(( text = COM_ParseFile( text, key, sizeof( key ))) != NULL && key[0] != '}' )
		{
			if(( text = COM_ParseFile( text, value, sizeof( value ))) == NULL )
				break;
			if( !Q_strcmp( key, "classname" ))
				Q_strncpy( cls, value, sizeof( cls ));
			else if( !Q_strcmp( key, "targetname" ))
				Q_strncpy( tn, value, sizeof( tn ));
		}
		Con_Reportf( "  lazy %3d %s '%s' %s edict=%d%s\n", i, cls, tn, spawned ? "spawned" : "pending", edict,
			spawned && edict > 0 && ( SV_EdictNum( edict )->free ) ? " (gone: freed after use)" : "" );
	}
}

static void SV_GCLazyReport_f( void )
{
	SV_GCLazyReport( "report", true );
}

/* With sv_gc_lazy_log 1: a one-line state every 60 s of server time, so a bot or round log can be lined up with the
 * game DLL's own "DoD round restart" line (the engine does not see the DLL's round logic). Idle otherwise. */
void SV_GCLazyLogicTick( void )
{
	static double next;

	if( !gc_lazy_active || sv.time < next )
		return;
	if( !SV_GCLazyLogAll())
	{
		next = sv.time + 30.0;
		return;
	}
	next = sv.time + 60.0;
	SV_GCLazyReport( "tick", false );
}

static void SV_GCLazyMaterialize( const char *name )
{
	sv_lazy_ctx_t ctx;
	int n;

	ctx.name = name;
	n = LazyLogic_Materialize( LazyLogic_Hash( name ), SV_GCLazySpawn, &ctx );
	if( LazyLogic_Failed() != gc_lazy_fail_seen )
	{
		if( gc_lazy_fail_logs++ < 8 || SV_GCLazyLogAll())
			Con_Reportf( S_WARN "Xash3D GameCube: lazy logic could not spawn '%s' now (%d failures so far, edicts %d, heap %s); it stays pending\n",
				name, LazyLogic_Failed(), svgame.numEntities, Q_memprint( GC_MemHeapFreeBytes( )));
		gc_lazy_fail_seen = LazyLogic_Failed();
	}
	if( n && ( gc_lazy_logs++ < 24 || SV_GCLazyLogAll()))
		Con_Reportf( "Xash3D GameCube: lazy logic spawned %d x '%s' (pending %d of %d, edicts %d, heap %s)\n",
			n, name, LazyLogic_Pending(), LazyLogic_Total(), svgame.numEntities, Q_memprint( GC_MemHeapFreeBytes( )));
}
#endif

/*
=========
SV_FindEntityByString

=========
*/
static edict_t *GAME_EXPORT SV_FindEntityByString( edict_t *pStartEdict, const char *pszField, const char *pszValue )
{
	int		e = 0;
	const TYPEDESCRIPTION	*desc = NULL;

	if( COM_StringEmptyOrNULL( pszValue ))
		return svgame.edicts;

	if( pStartEdict ) e = NUM_FOR_EDICT( pStartEdict );

#if XASH_GAMECUBE
	/* The start of a scan by name: bring in the deferred logic entities of that name first. */
	if( gc_lazy_active && e == 0 && LazyLogic_Pending() > 0 && !Q_strcmp( pszField, "targetname" ))
		SV_GCLazyMaterialize( pszValue );
#endif

	for( int i = 0; i < ARRAYSIZE( gEntvarsDescription ); i++ )
	{
		if( !Q_strcmp( pszField, gEntvarsDescription[i].fieldName ))
		{
			desc = &gEntvarsDescription[i];
			break;
		}
	}

	if( desc == NULL )
	{
		Con_Printf( S_ERROR "FindEntityByString: field %s not a string\n", pszField );
		return svgame.edicts;
	}

	for( e++; e < svgame.numEntities; e++ )
	{
		edict_t *ed = SV_EdictNum( e );
		const char *t;

		if( !SV_IsValidEdict( ed )) continue;

		if( e <= svs.maxclients && !SV_ClientFromEdict( ed, ( svs.maxclients != 1 )))
			continue;

		switch( desc->fieldType )
		{
		case FIELD_STRING:
		case FIELD_MODELNAME:
		case FIELD_SOUNDNAME:
			t = SV_GetString( *(string_t *)&((byte *)&ed->v)[desc->fieldOffset] );
			if( t != NULL && t != svgame.globals->pStringBase )
			{
				if( !Q_strcmp( t, pszValue ))
					return ed;
			}
			break;
		default:
			ASSERT( 0 );
			break;
		}
	}

	return svgame.edicts;
}

/*
=========
SV_FindGlobalEntity

ripped out from the hl.dll
=========
*/
edict_t *SV_FindGlobalEntity( string_t classname, string_t globalname )
{
	edict_t *pent = SV_FindEntityByString( NULL,  "globalname", SV_GetString( globalname ));

	if( SV_IsValidEdict( pent ))
	{
		// don't spam about error - game code already tell us
		if( Q_strcmp( SV_ClassName( pent ), SV_GetString( classname )))
			pent = NULL;
	}

	return pent;
}

/*
=================
pfnFindEntityInSphere

find the entity in sphere
=================
*/
static edict_t *GAME_EXPORT pfnFindEntityInSphere( edict_t *pStartEdict, const float *org, float flRadius )
{
	int	e = 0;

	flRadius *= flRadius;

	if( SV_IsValidEdict( pStartEdict ))
		e = NUM_FOR_EDICT( pStartEdict );

	for( e++; e < svgame.numEntities; e++ )
	{
		edict_t *ent = SV_EdictNum( e );
		float distSquared = 0.0f;

		if( !SV_IsValidEdict( ent ))
			continue;

		// ignore clients that not in a game
		if( e <= svs.maxclients && !SV_ClientFromEdict( ent, true ))
			continue;

		for( int j = 0; j < 3 && distSquared <= flRadius; j++ )
		{
			float eorg;

			if( org[j] < ent->v.absmin[j] )
				eorg = org[j] - ent->v.absmin[j];
			else if( org[j] > ent->v.absmax[j] )
				eorg = org[j] - ent->v.absmax[j];
			else eorg = 0.0f;

			distSquared += eorg * eorg;
		}

		if( distSquared < flRadius )
			return ent;
	}

	return svgame.edicts;
}

/*
=================
SV_CheckClientPVS

build the new client PVS
=================
*/
static int SV_CheckClientPVS( int check, qboolean bMergePVS )
{
	byte		*pvs;
	vec3_t		vieworg;
	sv_client_t	*cl;
	int		i;
	edict_t		*ent = NULL;

	// cycle to the next one
	check = bound( 1, check, svs.maxclients );

	if( check == svs.maxclients )
		i = 1; // reset cycle
	else i = check + 1;

	for( ;; i++ )
	{
		if( i == ( svs.maxclients + 1 ))
			i = 1;

		ent = SV_EdictNum( i );
		if( i == check ) break; // didn't find anything else

		if( ent->free || !ent->pvPrivateData || FBitSet( ent->v.flags, FL_NOTARGET ))
			continue;

		// anything that is a client, or has a client as an enemy
		break;
	}

	cl = SV_ClientFromEdict( ent, true );
	memset( clientpvs, 0xFF, world.visbytes );

	// get the PVS for the entity
	VectorAdd( ent->v.origin, ent->v.view_ofs, vieworg );
	pvs = Mod_GetPVSForPoint( vieworg );
	if( pvs ) memcpy( clientpvs, pvs, world.visbytes );

	// transition in progress
	if( !cl ) return i;

	// now merge PVS with all the portal cameras
	for( int k = 0; k < cl->num_viewents && bMergePVS; k++ )
	{
		edict_t	*view = cl->viewentity[k];

		if( !SV_IsValidEdict( view ))
			continue;

		VectorAdd( view->v.origin, view->v.view_ofs, vieworg );
		pvs = Mod_GetPVSForPoint( vieworg );

		for( int j = 0; j < world.visbytes && pvs; j++ )
			SetBits( clientpvs[j], pvs[j] );
	}

	return i;
}

/*
=================
pfnFindClientInPVS

=================
*/
static edict_t* GAME_EXPORT pfnFindClientInPVS( edict_t *pEdict )
{
	edict_t	*pClient;
	vec3_t	view;
	float	delta;
	model_t	*mod;
	qboolean	bMergePVS;
	mleaf_t	*leaf;

	if( !SV_IsValidEdict( pEdict ))
		return svgame.edicts;

	delta = ( sv.time - sv.lastchecktime );

	// don't merge visibility for portal entity, only for monsters
	bMergePVS = FBitSet( pEdict->v.flags, FL_MONSTER ) ? true : false;

	// find a new check if on a new frame
	if( delta < 0.0f || delta >= 0.1f )
	{
		sv.lastcheck = SV_CheckClientPVS( sv.lastcheck, bMergePVS );
		sv.lastchecktime = sv.time;
	}

	// return check if it might be visible
	pClient = SV_EdictNum( sv.lastcheck );

	if( !SV_ClientFromEdict( pClient, true ))
		return svgame.edicts;

	mod = SV_ModelHandle( pEdict->v.modelindex );

	// portals & monitors
	// NOTE: this specific break "radiaton tick" in normal half-life. use only as feature
	if( FBitSet( host.features, ENGINE_PHYSICS_PUSHER_EXT ) && mod && mod->type == mod_brush && !FBitSet( mod->flags, MODEL_HAS_ORIGIN ))
	{
		// handle PVS origin for bmodels
		VectorAverage( pEdict->v.mins, pEdict->v.maxs, view );
		VectorAdd( view, pEdict->v.origin, view );
	}
	else
	{
		VectorAdd( pEdict->v.origin, pEdict->v.view_ofs, view );
	}

	leaf = Mod_PointInLeaf( view, sv.worldmodel->nodes, sv.worldmodel );

	if( CHECKVISBIT( clientpvs, leaf->cluster ))
		return pClient; // client which currently in PVS

	return svgame.edicts;
}

/*
=================
pfnEntitiesInPVS

=================
*/
static edict_t *pfnEntitiesInPVS( edict_t *pview )
{
	edict_t	*pchain;
	vec3_t	viewpoint;

	if( !SV_IsValidEdict( pview ))
		return NULL;

	VectorAdd( pview->v.origin, pview->v.view_ofs, viewpoint );
	pchain = SV_EdictNum( 0 );

	for( int i = 1; i < svgame.numEntities; i++ )
	{
		edict_t *pent = SV_EdictNum( i );
		edict_t *ptest;

		if( !SV_IsValidEdict( pent ))
			continue;

		if( pent->v.movetype == MOVETYPE_FOLLOW && SV_IsValidEdict( pent->v.aiment ))
			ptest = pent->v.aiment;
		else ptest = pent;

		if( SV_BoxInPVS( viewpoint, ptest->v.absmin, ptest->v.absmax ))
		{
			pent->v.chain = pchain;
			pchain = pent;
		}
	}

	return pchain;
}

/*
==============
pfnMakeVectors

==============
*/
static void GAME_EXPORT pfnMakeVectors( const float *rgflVector )
{
	AngleVectors( rgflVector, svgame.globals->v_forward, svgame.globals->v_right, svgame.globals->v_up );
}

/*
==============
pfnRemoveEntity

free edict private mem, unlink physics etc
==============
*/
static void GAME_EXPORT pfnRemoveEntity( edict_t *e )
{
	if( !SV_IsValidEdict( e ))
		return;

	// never free client or world entity
	if( NUM_FOR_EDICT( e ) < ( svs.maxclients + 1 ))
	{
		Con_Printf( S_ERROR "can't delete %s\n", ( e == SV_EdictNum( 0 )) ? "world" : "client" );
		return;
	}

	SV_FreeEdict( e );
}

/*
==============
pfnCreateNamedEntity

==============
*/
static edict_t *GAME_EXPORT pfnCreateNamedEntity( string_t className )
{
	return SV_CreateNamedEntity( NULL, className );
}

/*
=============
pfnMakeStatic

move entity to client
=============
*/
static void GAME_EXPORT pfnMakeStatic( edict_t *ent )
{
	entity_state_t	*state;

	if( !SV_IsValidEdict( ent ))
		return;

	// fill the entity state
	state = &svs.static_entities[sv.num_static_entities];	// allocate a new one
	svgame.dllFuncs.pfnCreateBaseline( false, NUM_FOR_EDICT( ent ), state, ent, 0, vec3_origin, vec3_origin );
	state->messagenum = ent->v.model; // member modelname

	if( SV_CreateStaticEntity( &sv.signon, sv.num_static_entities ))
		sv.num_static_entities++;

	// remove at end of the frame
	SetBits( ent->v.flags, FL_KILLME );
}

/*
=============
pfnEntIsOnFloor

legacy builtin
=============
*/
static int GAME_EXPORT pfnEntIsOnFloor( edict_t *e )
{
	if( !SV_IsValidEdict( e ))
		return 0;

	return SV_CheckBottom( e, MOVE_NORMAL );
}

/*
===============
pfnDropToFloor

===============
*/
int GAME_EXPORT pfnDropToFloor( edict_t *e )
{
	qboolean	monsterClip;
	trace_t	trace;

	if( !SV_IsValidEdict( e ))
		return 0;

#if XASH_GAMECUBE
	if( Sys_CheckParm( "-gcnewgame" ) && e->v.flags & FL_CLIENT )
		Con_Reportf( "Xash3D GameCube: DropToFloor begin player edict=%d\n",
			NUM_FOR_EDICT( e ));
#endif

	monsterClip = FBitSet( e->v.flags, FL_MONSTERCLIP ) ? true : false;
	vec3_t end = Vec3( e->v.origin );
	/* Some GameCube smoke maps place info_player_start above a long shaft.
	 * The stock 256-unit probe misses the actual floor, leaving the player
	 * to fall into a death state before the first gameplay input. */
	float drop_distance = 256.0f;
	if( Sys_CheckParm( "-gcnewgame" ) && FBitSet( e->v.flags, FL_CLIENT ))
		drop_distance = 1024.0f;
	end[2] -= drop_distance;

	trace = SV_Move( e->v.origin, e->v.mins, e->v.maxs, end, MOVE_NORMAL, e, monsterClip );

#if XASH_GAMECUBE
	if( Sys_CheckParm( "-gcnewgame" ) && e->v.flags & FL_CLIENT )
		Con_Reportf( "Xash3D GameCube: DropToFloor ready frac=%.3f allsolid=%d\n",
			trace.fraction, trace.allsolid ? 1 : 0 );
#endif

	if( trace.allsolid )
		return -1;

	if( trace.fraction == 1.0f )
		return 0;

	VectorCopy( trace.endpos, e->v.origin );
	SV_LinkEdict( e, false );
	SetBits( e->v.flags, FL_ONGROUND );
	e->v.groundentity = trace.ent;

	return 1;
}

/*
===============
pfnWalkMove

===============
*/
static int GAME_EXPORT pfnWalkMove( edict_t *ent, float yaw, float dist, int iMode )
{
	if( !SV_IsValidEdict( ent ))
		return 0;

	if( !FBitSet( ent->v.flags, FL_FLY|FL_SWIM|FL_ONGROUND ))
		return 0;

	yaw = DEG2RAD( yaw );
	vec3_t move = { cos( yaw ) * dist, sin( yaw ) * dist, 0.0f };

	switch( iMode )
	{
	case WALKMOVE_NORMAL:
		return SV_MoveStep( ent, move, true );
	case WALKMOVE_WORLDONLY:
		return SV_MoveTest( ent, move, true );
	case WALKMOVE_CHECKONLY:
		return SV_MoveStep( ent, move, false);
	default:
		Host_Error( "%s: unknown mode %d\n", __func__, iMode );
	}
	return 0;
}

/*
=================
pfnSetOrigin

=================
*/
static void GAME_EXPORT pfnSetOrigin( edict_t *e, const float *rgflOrigin )
{
	if( !SV_IsValidEdict( e ))
		return;

	VectorCopy( rgflOrigin, e->v.origin );
	SV_LinkEdict( e, false );
}

/*
=================
SV_BuildSoundMsg

=================
*/
int SV_BuildSoundMsg( sizebuf_t *msg, edict_t *ent, int chan, const char *sample, int vol, float attn, int flags, int pitch, const vec3_t pos )
{
	int	entityIndex;
	int	sound_idx;
	qboolean	spawn;

	if( vol < 0 || vol > 255 )
	{
		Con_Reportf( S_ERROR "%s: volume = %i\n", __func__, vol );
		vol = bound( 0, vol, 255 );
	}

	if( attn < 0.0f || attn > 4.0f )
	{
		Con_Reportf( S_ERROR "%s: attenuation %g must be in range 0-4\n", __func__, attn );
		attn = bound( 0.0f, attn, 4.0f );
	}

	if( chan < 0 || chan > 7 )
	{
		Con_Reportf( S_ERROR "%s: channel must be in range 0-7\n", __func__ );
		chan = bound( 0, chan, 7 );
	}

	if( pitch < 0 || pitch > 255 )
	{
		Con_Reportf( S_ERROR "%s: pitch = %i\n", __func__, pitch );
		pitch = bound( 0, pitch, 255 );
	}

	if( COM_StringEmptyOrNULL( sample ))
	{
		Con_Reportf( S_ERROR "%s: passed NULL sample\n", __func__ );
		return 0;
	}

	if( sample[0] == '!' && Q_isdigit( sample + 1 ))
	{
		sound_idx = Q_atoi( sample + 1 );

		if( sound_idx >= MAX_SOUNDS_NONSENTENCE )
		{
			SetBits( flags, SND_SENTENCE|SND_SEQUENCE );
			sound_idx -= MAX_SOUNDS_NONSENTENCE;
		}
		else SetBits( flags, SND_SENTENCE );
	}
	else if( sample[0] == '#' && Q_isdigit( sample + 1 ))
	{
		SetBits( flags, SND_SENTENCE|SND_SEQUENCE );
		sound_idx = Q_atoi( sample + 1 );
	}
	else
	{
		// '*' is special symbol to handle stream sounds
		// (CHAN_VOICE but cannot be overriden)
		// originally handled on client side
		if( *sample == '*' )
			chan = CHAN_STREAM;

		// precache_sound can be used twice: cache sounds when loading
		// and return sound index when server is active
		sound_idx = SV_SoundIndex( sample );

		if( !sound_idx )
		{
			Con_Printf( S_ERROR "%s: %s not precached (%d)\n", __func__, sample, sound_idx );
			return 0;
		}
	}

	spawn = FBitSet( flags, SND_RESTORE_POSITION ) ? false : true;

	if( SV_IsValidEdict( ent ))
		entityIndex = NUM_FOR_EDICT( ent );
	else entityIndex = 0; // assume world

	if( vol != 255 ) SetBits( flags, SND_VOLUME );
	if( attn != ATTN_NONE ) SetBits( flags, SND_ATTENUATION );
	if( pitch != PITCH_NORM ) SetBits( flags, SND_PITCH );

	// not sending (because this is out of range)
	ClearBits( flags, SND_RESTORE_POSITION );
	ClearBits( flags, SND_FILTER_CLIENT );
	ClearBits( flags, SND_SPAWNING );

	if( spawn ) MSG_BeginServerCmd( msg, svc_sound );
	else MSG_BeginServerCmd( msg, svc_restoresound );
	MSG_WriteUBitLong( msg, flags, MAX_SND_FLAGS_BITS );
	MSG_WriteUBitLong( msg, sound_idx, MAX_SOUND_BITS );
	MSG_WriteUBitLong( msg, chan, MAX_SND_CHAN_BITS );

	if( FBitSet( flags, SND_VOLUME )) MSG_WriteByte( msg, vol );
	if( FBitSet( flags, SND_ATTENUATION )) MSG_WriteByte( msg, Q_min( attn * 64, 255 ));
	if( FBitSet( flags, SND_PITCH )) MSG_WriteByte( msg, pitch );

	MSG_WriteUBitLong( msg, entityIndex, MAX_ENTITY_BITS );
	MSG_WriteVec3Coord( msg, pos );

	return 1;
}

/*
=================
SV_StartSound

=================
*/
void GAME_EXPORT SV_StartSound( edict_t *ent, int chan, const char *sample, float vol, float attn, int flags, int pitch )
{
	qboolean	filter = false;
	int	msg_dest;
	vec3_t	origin;

	if( !SV_IsValidEdict( ent ))
		return;

	VectorAverage( ent->v.mins, ent->v.maxs, origin );
	VectorAdd( origin, ent->v.origin, origin );

	if( FBitSet( flags, SND_SPAWNING ))
		msg_dest = MSG_INIT;
	else if( chan == CHAN_STATIC )
		msg_dest = MSG_ALL;
	else if( FBitSet( host.features, ENGINE_QUAKE_COMPATIBLE ))
		msg_dest = MSG_ALL;
	else msg_dest = (svs.maxclients <= 1 ) ? MSG_ALL : MSG_PAS_R;

	// always sending stop sound command
	if( FBitSet( flags, SND_STOP ))
		msg_dest = MSG_ALL;

	if( FBitSet( flags, SND_FILTER_CLIENT ))
		filter = true;

	if( SV_BuildSoundMsg( &sv.multicast, ent, chan, sample, vol * 255, attn, flags, pitch, origin ))
	{
#if XASH_GAMECUBE
		if( sample && sample[0]
			&& ( Sys_CheckParm( "-gcnewgame" )
				|| Sys_CheckParm( "-gcworldrender" )
				|| Sys_CheckParm( "-gclistenserver" )))
		{
			static int gc_intro_snd_log;
			if( gc_intro_snd_log < 24 )
			{
				Con_Reportf( "Xash3D GameCube: G278 sound chan=%d sample=%s\n",
					chan, sample );
				gc_intro_snd_log++;
			}
		}
		/* Entities are drawn from their edicts on the world-render route and
		 * no client reads this message: a voice line is streamed instead. */
		if( chan == CHAN_VOICE && sample && Sys_CheckParm( "-gcworldrender" )
			&& !FBitSet( flags, SND_STOP|SND_CHANGE_VOL|SND_CHANGE_PITCH ))
		{
			extern qboolean GC_VoiceStreamStart( int ent, const char *sample, float vol, float attn );

			GC_VoiceStreamStart( NUM_FOR_EDICT( ent ), sample, vol, attn );
		}
		/* Any other channel: the few game sounds the Lost Coast soundscape
		 * pack carries (a soldier's SMG shot), from where the entity stands.
		 * Other games' packs name none, so nothing changes for them. */
		else if( chan != CHAN_VOICE && sample && Sys_CheckParm( "-gcworldrender" )
			&& !FBitSet( flags, SND_STOP|SND_CHANGE_VOL|SND_CHANGE_PITCH ))
		{
			extern qboolean GC_SoundscapeGameSound( const char *sample, const float *org, float vol, float attn, int pitch );
			vec3_t at;

			VectorAverage( ent->v.mins, ent->v.maxs, at );
			VectorAdd( at, ent->v.origin, at );
			GC_SoundscapeGameSound( sample, at, vol, attn, pitch > 0 ? pitch : PITCH_NORM );
		}
#endif
		SV_Multicast( msg_dest, origin, NULL, false, filter );
	}
}

/*
=================
pfnEmitAmbientSound

=================
*/
static void GAME_EXPORT pfnEmitAmbientSound( edict_t *ent, float *pos, const char *sample, float vol, float attn, int flags, int pitch )
{
	int	msg_dest;

	if( sv.state == ss_loading )
		SetBits( flags, SND_SPAWNING );

	if( FBitSet( flags, SND_SPAWNING ))
		msg_dest = MSG_INIT;
	else msg_dest = MSG_ALL;

	// always sending stop sound command
	if( FBitSet( flags, SND_STOP ))
		msg_dest = MSG_ALL;

	if( SV_BuildSoundMsg( &sv.multicast, ent, CHAN_STATIC, sample, vol * 255, attn, flags, pitch, pos ))
	{
#if XASH_GAMECUBE
		if( sample && !Q_strnicmp( sample, "tride/", 6 ))
			Con_Reportf( "Xash3D GameCube: VO emit %s dest=%d flags=%d\n", sample, msg_dest, flags );
#endif
		SV_Multicast( msg_dest, pos, NULL, false, false );
	}
#if XASH_GAMECUBE
	else if( sample && !Q_strnicmp( sample, "tride/", 6 ))
		Con_Reportf( "Xash3D GameCube: VO emit %s not sent\n", sample );
#endif
}

/*
=================
pfnTraceLine

=================
*/
static void GAME_EXPORT pfnTraceLine( const float *v1, const float *v2, int fNoMonsters, edict_t *pentToSkip, TraceResult *ptr )
{
	trace_t	trace;

#if XASH_GAMECUBE
	/* CapFaces: hull0/planes may still sit in BSP scratch. UpdateStatusBar →
	 * SV_Move → PM_RecursiveHullCheck Guru'd after drawn=365 (014249/015156).
	 * With a WorldDL pack the load keeps real hull0 clipnodes (bots already
	 * PM_Move on them), and stubbing every trace to fraction 1 meant no
	 * bullet ever hit a player or the floor (ceres lt3: frac=1.00 into a
	 * target's box). Only stub when hull0 was collapsed. */
	if( Sys_CheckParm( "-gcworldrender" ) && !Mod_GCWorldTraceReady( sv.worldmodel ))
	{
		memset( &trace, 0, sizeof( trace ));
		trace.fraction = 1.0f;
		VectorCopy( v2, trace.endpos );
		trace.ent = svgame.edicts;
		SV_ConvertTrace( ptr, &trace );
		return;
	}
	/* Lean: point-sized ClipMove/SV_Move hung (G120). Hull world-only clip
	 * matches working FillUsercmd aim; entity ClipToLinks still deferred. */
	if( Sys_CheckParm( "-gcnewgame" ) && !Sys_CheckParm( "-gcfullphysics" ))
	{
		vec3_t mins, maxs;

		mins[0] = mins[1] = -16.0f;
		mins[2] = -36.0f;
		maxs[0] = maxs[1] = 16.0f;
		maxs[2] = 36.0f;
		memset( &trace, 0, sizeof( trace ));
		SV_ClipMoveToEntity( SV_EdictNum( 0 ), v1, mins, maxs, v2, &trace );
		if( !SV_IsValidEdict( trace.ent ))
			trace.ent = svgame.edicts;
		SV_ConvertTrace( ptr, &trace );
		return;
	}
#endif
	trace = SV_Move( v1, vec3_origin, vec3_origin, v2, fNoMonsters, pentToSkip, false );
	if( !SV_IsValidEdict( trace.ent ))
		trace.ent = svgame.edicts;
	SV_ConvertTrace( ptr, &trace );
}

/*
=================
pfnTraceToss

=================
*/
static void GAME_EXPORT pfnTraceToss( edict_t *pent, edict_t *pentToIgnore, TraceResult *ptr )
{
	trace_t	trace;

	if( !SV_IsValidEdict( pent ))
		return;

	trace = SV_MoveToss( pent, pentToIgnore );
	SV_ConvertTrace( ptr, &trace );
}

/*
=================
pfnTraceHull

=================
*/
static void GAME_EXPORT pfnTraceHull( const float *v1, const float *v2, int fNoMonsters, int hullNumber, edict_t *pentToSkip, TraceResult *ptr )
{
	trace_t	trace;

	if( hullNumber < 0 || hullNumber > 3 )
		hullNumber = 0;

	trace = SV_Move( v1, sv.worldmodel->hulls[hullNumber].clip_mins, sv.worldmodel->hulls[hullNumber].clip_maxs, v2, fNoMonsters, pentToSkip, false );
	SV_ConvertTrace( ptr, &trace );
}

/*
=============
pfnTraceMonsterHull

=============
*/
static int GAME_EXPORT pfnTraceMonsterHull( edict_t *pEdict, const float *v1, const float *v2, int fNoMonsters, edict_t *pentToSkip, TraceResult *ptr )
{
	qboolean	monsterClip;
	trace_t	trace;

	if( !SV_IsValidEdict( pEdict ))
		return 0;

	monsterClip = FBitSet( pEdict->v.flags, FL_MONSTERCLIP ) ? true : false;
	trace = SV_Move( v1, pEdict->v.mins, pEdict->v.maxs, v2, fNoMonsters, pentToSkip, monsterClip );
	SV_ConvertTrace( ptr, &trace );

	if( trace.allsolid || trace.fraction != 1.0f )
		return true;
	return false;
}

/*
=============
pfnTraceModel

=============
*/
static void GAME_EXPORT pfnTraceModel( const float *v1, const float *v2, int hullNumber, edict_t *pent, TraceResult *ptr )
{
	float	*mins, *maxs;
	model_t	*model;
	trace_t	trace;

	if( !SV_IsValidEdict( pent ))
		return;

	if( hullNumber < 0 || hullNumber > 3 )
		hullNumber = 0;

	mins = sv.worldmodel->hulls[hullNumber].clip_mins;
	maxs = sv.worldmodel->hulls[hullNumber].clip_maxs;
	model = SV_ModelHandle( pent->v.modelindex );

	if( pent->v.solid == SOLID_CUSTOM )
	{
		// NOTE: always goes through custom clipping move
		// even if our callbacks is not initialized
		SV_CustomClipMoveToEntity( pent, v1, mins, maxs, v2, &trace );
	}
	else if( model && model->type == mod_brush )
	{
		int oldmovetype = pent->v.movetype;
		int oldsolid = pent->v.solid;
		pent->v.movetype = MOVETYPE_PUSH;
		pent->v.solid = SOLID_BSP;

		SV_ClipMoveToEntity( pent, v1, mins, maxs, v2, &trace );

		pent->v.movetype = oldmovetype;
		pent->v.solid = oldsolid;
	}
	else
	{
		SV_ClipMoveToEntity( pent, v1, mins, maxs, v2, &trace );
	}

	SV_ConvertTrace( ptr, &trace );
}

/*
=============
pfnTraceTexture

returns texture basename
=============
*/
static const char *pfnTraceTexture( edict_t *pTextureEntity, const float *v1, const float *v2 )
{
	if( !SV_IsValidEdict( pTextureEntity ))
		return NULL;

	return SV_TraceTexture( pTextureEntity, v1, v2 );
}

/*
=============
pfnTraceSphere

OBSOLETE, UNUSED
=============
*/
static void GAME_EXPORT pfnTraceSphere( const float *v1, const float *v2, int fNoMonsters, float radius, edict_t *pentToSkip, TraceResult *ptr )
{
}

/*
=============
pfnGetAimVector

NOTE: speed is unused
=============
*/
static void GAME_EXPORT pfnGetAimVector( edict_t* ent, float speed, float *rgflReturn )
{
	edict_t		*check;
	vec3_t		start, dir, end, bestdir;
	float		bestdist;
	trace_t		tr;

	VectorCopy( svgame.globals->v_forward, rgflReturn );	// assume failure if it returns early

	if( !SV_IsValidEdict( ent ) || FBitSet( ent->v.flags, FL_FAKECLIENT ))
		return;

	VectorCopy( ent->v.origin, start );
	VectorAdd( start, ent->v.view_ofs, start );

	// try sending a trace straight
	VectorCopy( svgame.globals->v_forward, dir );
	VectorMA( start, 2048, dir, end );
	tr = SV_Move( start, vec3_origin, vec3_origin, end, MOVE_NORMAL, ent, false );

	// don't aim at teammate
	if( tr.ent && ( tr.ent->v.takedamage == DAMAGE_AIM || ent->v.team <= 0 || ent->v.team != tr.ent->v.team ))
		return;

	// try all possible entities
	VectorCopy( svgame.globals->v_forward, bestdir );
	if( sv_allow_autoaim.value )
		bestdist = sv_aim.value;
	else bestdist = 0;

	check = SV_EdictNum( 1 ); // start at first client
	for( int i = 1; i < svgame.numEntities; i++, check++ )
	{
		float dist;

		if( check->v.takedamage != DAMAGE_AIM )
			continue;

		if( FBitSet( check->v.flags, FL_FAKECLIENT ))
			continue;

		if( ent->v.team > 0 && ent->v.team == check->v.team )
			continue;

		if( check == ent )
			continue;

		for( int j = 0; j < 3; j++ )
			end[j] = check->v.origin[j] + 0.5f * (check->v.mins[j] + check->v.maxs[j]);

		VectorSubtract( end, start, dir );
		VectorNormalize( dir );
		dist = DotProduct( dir, svgame.globals->v_forward );

		if( dist < bestdist )
			continue; // to far to turn

		tr = SV_Move( start, vec3_origin, vec3_origin, end, MOVE_NORMAL, ent, false );

		if( tr.ent == check )
		{
			// can shoot at this one
			VectorCopy( dir, bestdir );
			bestdist = dist;
		}
	}

	VectorCopy( bestdir, rgflReturn );
}

/*
=========
pfnServerCommand

=========
*/
static void GAME_EXPORT pfnServerCommand( const char* str )
{
	if( !SV_IsValidCmd( str ))
		Con_Printf( S_ERROR "bad server command %s\n", str );
	else Cbuf_AddText( str );
}

/*
=========
pfnServerExecute

=========
*/
static void GAME_EXPORT pfnServerExecute( void )
{
	Cbuf_Execute();
}

/*
=========
pfnClientCommand

=========
*/
void GAME_EXPORT pfnClientCommand( edict_t* pEdict, char* szFmt, ... ) FORMAT_CHECK( 2 );
void GAME_EXPORT pfnClientCommand( edict_t* pEdict, char* szFmt, ... )
{
	sv_client_t	*cl;
	string		buffer;
	va_list		args;

	if( sv.state != ss_active )
		return; // early out

	if(( cl = SV_ClientFromEdict( pEdict, false )) == NULL )
	{
		Con_Printf( S_ERROR "stuffcmd: client is not spawned!\n" );
		return;
	}

	if( FBitSet( cl->flags, FCL_FAKECLIENT ))
		return;

	va_start( args, szFmt );
	Q_vsnprintf( buffer, MAX_STRING, szFmt, args );
	va_end( args );

	if( SV_IsValidCmd( buffer ))
	{
		MSG_BeginServerCmd( &cl->netchan.message, svc_stufftext );
		MSG_WriteString( &cl->netchan.message, buffer );
	}
	else Con_Printf( S_ERROR "Tried to stuff bad command %s\n", buffer );
}

/*
=================
pfnParticleEffect

Make sure the event gets sent to all clients
=================
*/
static void GAME_EXPORT pfnParticleEffect( const float *org, const float *dir, float color, float count )
{
	int	v;

	if( MSG_GetNumBytesLeft( &sv.datagram ) < 16 )
		return;

	MSG_BeginServerCmd( &sv.datagram, svc_particle );
	MSG_WriteVec3Coord( &sv.datagram, org );
	v = bound( -128, dir[0] * 16.0f, 127 );
	MSG_WriteChar( &sv.datagram, v );
	v = bound( -128, dir[1] * 16.0f, 127 );
	MSG_WriteChar( &sv.datagram, v );
	v = bound( -128, dir[2] * 16.0f, 127 );
	MSG_WriteChar( &sv.datagram, v );
	MSG_WriteByte( &sv.datagram, count );
	MSG_WriteByte( &sv.datagram, color );
	MSG_WriteByte( &sv.datagram, 0 ); // z-vel
}

/*
===============
pfnLightStyle

===============
*/
static void GAME_EXPORT pfnLightStyle( int style, const char* val )
{
	if( style < 0 )
		style = 0;

	if( style >= MAX_LIGHTSTYLES )
	{
		Host_Error( "%s: style: %i >= %d", __func__, style, MAX_LIGHTSTYLES );
		return;
	}

	if( sv.loadgame )
		return; // don't let the world overwrite our restored styles

	SV_SetLightStyle( style, val, 0.0f ); // set correct style
}

/*
=================
pfnDecalIndex

register decal name on client
=================
*/
int GAME_EXPORT pfnDecalIndex( const char *m )
{
	if( COM_StringEmptyOrNULL( m ))
		return -1;

	for( int i = 1; i < MAX_DECALS && host.draw_decals[i][0]; i++ )
	{
		if( !Q_stricmp( host.draw_decals[i], m ))
			return i;
	}

	return -1;
}

static int SV_CanRewriteMessage( int msg_num )
{
	// feature is disabled
	if( !FBitSet( host.bugcomp, BUGCOMP_MESSAGE_REWRITE_FACILITY_FLAG ))
		return 0;

	switch( msg_num )
	{
	case svc_goldsrc_spawnstaticsound:
		return svc_sound;
	}

	return 0;
}

static qboolean SV_RewriteMessage( void )
{
	vec3_t origin;
	const char *sample = NULL;
	float vol, attn;
	int ent, pitch, flags, idx;
	int cmd;

	MSG_SeekToBit( &sv.multicast, svgame.msg_rewrite_pos, SEEK_SET );

	cmd = MSG_ReadCmd( &sv.multicast, NS_SERVER );

	switch( cmd )
	{
	case svc_goldsrc_spawnstaticsound:
		MSG_ReadVec3Coord( &sv.multicast, origin );
		idx   = MSG_ReadShort( &sv.multicast );
		vol   = MSG_ReadByte( &sv.multicast );
		attn  = MSG_ReadByte( &sv.multicast ) / 64.0f;
		ent   = MSG_ReadShort( &sv.multicast );
		pitch = MSG_ReadByte( &sv.multicast );
		flags = MSG_ReadByte( &sv.multicast );

		if( FBitSet( flags, SND_SENTENCE ))
			sample = va( "!%i", idx );
		else if( idx >= 0 && idx < MAX_SOUNDS )
			sample = sv.sound_precache[idx];

		if( COM_StringEmptyOrNULL( sample ))
		{
			Con_Printf( S_ERROR "%s: unrecognized sample in svc_spawnstaticsound, index %d, flags 0x%x\n", __func__, idx, flags );
			return false;
		}

		MSG_SeekToBit( &sv.multicast, svgame.msg_rewrite_pos, SEEK_SET );
		return SV_BuildSoundMsg( &sv.multicast, SV_EdictNum( ent ), CHAN_STATIC, sample, vol, attn, flags, pitch, origin );
	}

	return false;
}

/*
=============
pfnMessageBegin

=============
*/
static void GAME_EXPORT pfnMessageBegin( int msg_dest, int msg_num, const float *pOrigin, edict_t *ed )
{
	int	iSize;

	if( svgame.msg_started )
		Host_Error( "%s: New message started when msg '%s' has not been sent yet\n", __func__, svgame.msg_name );
	svgame.msg_started = true;

	// check range
	msg_num = bound( svc_bad, msg_num, 255 );

	svgame.msg_rewrite_index = 0;
	svgame.msg_rewrite_pos = 0;

	if( msg_num <= svc_lastmsg )
	{
		// check if we should rewrite this message into something else...
		if( SV_CanRewriteMessage( msg_num ))
		{
			svgame.msg_index = -SV_CanRewriteMessage( msg_num );
			svgame.msg_name = svc_goldsrc_strings[msg_num] ? svc_goldsrc_strings[msg_num] : svc_strings[msg_num];
			svgame.msg_rewrite_index = msg_num;
			svgame.msg_rewrite_pos = MSG_TellBit( &sv.multicast );
		}
		else
		{
			svgame.msg_index = -msg_num; // this is a system message
			svgame.msg_name = svc_strings[msg_num];
		}

		if( msg_num == svc_temp_entity )
			iSize = -1; // temp entity have variable size
		else iSize = 0;
	}
	else
	{
		int i;

		// check for existing
		for( i = 1; i < MAX_USER_MESSAGES && svgame.msg[i].name[0]; i++ )
		{
			if( svgame.msg[i].number == msg_num )
				break; // found
		}

		if( i == MAX_USER_MESSAGES )
		{
			Host_Error( "%s: tried to send unregistered message %i\n", __func__, msg_num );
			return;
		}

		svgame.msg_name = svgame.msg[i].name;
		iSize = svgame.msg[i].size;
		svgame.msg_index = i;
	}

	MSG_WriteCmdExt( &sv.multicast, msg_num, NS_SERVER, svgame.msg_name );

	// save message destination
	if( pOrigin ) VectorCopy( pOrigin, svgame.msg_org );
	else VectorClear( svgame.msg_org );

	if( iSize == -1 )
	{
		// variable sized messages sent size as first short
		svgame.msg_size_index = MSG_GetNumBytesWritten( &sv.multicast );
		MSG_WriteWord( &sv.multicast, 0 ); // reserve space for now
	}
	else svgame.msg_size_index = -1; // message has constant size

	svgame.msg_realsize = 0;
	svgame.msg_dest = msg_dest;
	svgame.msg_ent = ed;

	// enable message tracing
	svgame.msg_trace = sv_trace_messages.value != 0 &&
		msg_num > svc_lastmsg &&
		Q_strcmp( svgame.msg_name, "ReqState" );

	if( svgame.msg_trace ) Con_Printf( "^3%s( %i, %s )\n", __func__, msg_dest, svgame.msg_name );
}

/*
=============
pfnMessageEnd

=============
*/
static void GAME_EXPORT pfnMessageEnd( void )
{
	const char	*name = "Unknown";
	float		*org = NULL;
	word realsize;

	if( svgame.msg_name ) name = svgame.msg_name;
	if( !svgame.msg_started ) Host_Error( "%s: called with no active message\n", __func__ );
	svgame.msg_started = false;

	if( MSG_CheckOverflow( &sv.multicast ))
	{
		Con_Printf( S_ERROR "%s: %s has overflow multicast buffer\n", __func__, name );
		MSG_Clear( &sv.multicast );
		return;
	}

	if( svgame.msg_rewrite_index != 0 )
	{
		if( SV_RewriteMessage( ))
		{
			if( MSG_CheckOverflow( &sv.multicast ))
			{
				Con_Printf( S_ERROR "%s: %s has overflow multicast buffer (post-rewrite)\n", __func__, name );
				MSG_Clear( &sv.multicast );
				return;
			}
		}
		else
		{
			Con_Printf( S_ERROR "%s: failed to rewrite message %s\n", __func__, name );
			MSG_Clear( &sv.multicast );
			return;
		}
	}

	// check for system message
	if( svgame.msg_index < 0 )
	{
		if( svgame.msg_size_index != -1 )
		{
			// variable sized message
			if( svgame.msg_realsize > MAX_USERMSG_LENGTH )
			{
				Con_Printf( S_ERROR "%s: %s too long (more than %d bytes)\n", __func__, name, MAX_USERMSG_LENGTH );
				MSG_Clear( &sv.multicast );
				return;
			}
			else if( svgame.msg_realsize < 0 )
			{
				Con_Printf( S_ERROR "%s: %s writes NULL message\n", __func__, name );
				MSG_Clear( &sv.multicast );
				return;
			}

			realsize = LittleShort( svgame.msg_realsize );
			memcpy( &sv.multicast.pData[svgame.msg_size_index], &realsize, sizeof( realsize ));
		}
	}
	else if( svgame.msg[svgame.msg_index].size != -1 )
	{
		int	expsize = svgame.msg[svgame.msg_index].size;
		int	realsize = svgame.msg_realsize;

		// compare sizes
		if( expsize != realsize )
		{
			Con_Printf( S_ERROR "%s: %s expected %i bytes, it written %i. Ignored.\n", __func__, name, expsize, realsize );
			MSG_Clear( &sv.multicast );
			return;
		}
	}
	else if( svgame.msg_size_index != -1 )
	{
		// variable sized message
		if( svgame.msg_realsize > MAX_USERMSG_LENGTH )
		{
			Con_Printf( S_ERROR "%s: %s too long (more than %d bytes)\n", __func__, name, MAX_USERMSG_LENGTH );
			MSG_Clear( &sv.multicast );
			return;
		}
		else if( svgame.msg_realsize < 0 )
		{
			Con_Printf( S_ERROR "%s: %s writes NULL message\n", __func__, name );
			MSG_Clear( &sv.multicast );
			return;
		}

		realsize = LittleShort( svgame.msg_realsize );
		memcpy( &sv.multicast.pData[svgame.msg_size_index], &realsize, sizeof( realsize ));
	}
	else
	{
		// this should never happen
		Con_Printf( S_ERROR "%s: %s have encountered error\n", __func__, name );
		MSG_Clear( &sv.multicast );
		return;
	}

	// update some messages in case their was format was changed and we want to keep backward compatibility
	if( svgame.msg_index < 0 )
	{
		if(( svgame.msg_index == -svc_finale || svgame.msg_index == -svc_cutscene ) && svgame.msg_realsize == 0 )
			MSG_WriteChar( &sv.multicast, 0 ); // write null string
	}

	if( !VectorIsNull( svgame.msg_org )) org = svgame.msg_org;
	svgame.msg_dest = bound( MSG_BROADCAST, svgame.msg_dest, MSG_SPEC );

	SV_Multicast( svgame.msg_dest, org, svgame.msg_ent, true, false );

	if( svgame.msg_trace ) Con_Printf( "^3%s()\n", __func__ );
}

/*
=============
pfnWriteByte

=============
*/
static void GAME_EXPORT pfnWriteByte( int iValue )
{
	if( iValue == -1 ) iValue = 0xFF; // convert char to byte
	MSG_WriteByte( &sv.multicast, (byte)iValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %i )\n", __func__, iValue );
	svgame.msg_realsize++;
}

/*
=============
pfnWriteChar

=============
*/
static void GAME_EXPORT pfnWriteChar( int iValue )
{
	MSG_WriteChar( &sv.multicast, (signed char)iValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %i )\n", __func__, iValue );
	svgame.msg_realsize++;
}

/*
=============
pfnWriteShort

=============
*/
static void GAME_EXPORT pfnWriteShort( int iValue )
{
	MSG_WriteShort( &sv.multicast, (short)iValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %i )\n", __func__, iValue );
	svgame.msg_realsize += 2;
}

/*
=============
pfnWriteLong

=============
*/
static void GAME_EXPORT pfnWriteLong( int iValue )
{
	MSG_WriteLong( &sv.multicast, iValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %i )\n", __func__, iValue );
	svgame.msg_realsize += 4;
}

/*
=============
pfnWriteAngle

this is low-res angle
=============
*/
static void GAME_EXPORT pfnWriteAngle( float flValue )
{
	int	iAngle = ((int)(( flValue ) * 256 / 360) & 255);

	MSG_WriteChar( &sv.multicast, iAngle );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %f )\n", __func__, flValue );
	svgame.msg_realsize += 1;
}

/*
=============
pfnWriteCoord

=============
*/
static void GAME_EXPORT pfnWriteCoord( float flValue )
{
	MSG_WriteCoord( &sv.multicast, flValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %f )\n", __func__, flValue );
	svgame.msg_realsize += 2;
}

/*
=============
pfnWriteString

=============
*/
static void GAME_EXPORT pfnWriteString( const char *src )
{
	MSG_WriteString( &sv.multicast, src );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %s )\n", __func__, src );

	// NOTE: some messages with constant string length can be marked as known sized
	svgame.msg_realsize += Q_strlen( src ) + 1;
}

/*
=============
pfnWriteEntity

=============
*/
static void GAME_EXPORT pfnWriteEntity( int iValue )
{
	if( iValue < 0 || iValue >= svgame.numEntities )
		Host_Error( "%s: invalid entnumber %i\n", __func__, iValue );
	MSG_WriteShort( &sv.multicast, (short)iValue );
	if( svgame.msg_trace ) Con_Printf( "\t^3%s( %i )\n", __func__, iValue );
	svgame.msg_realsize += 2;
}

/*
=============
pfnCvar_RegisterServerVariable

standard path to register game variable
=============
*/
static void GAME_EXPORT pfnCvar_RegisterServerVariable( cvar_t *variable )
{
	if( variable != NULL )
	{
		SetBits( variable->flags, FCVAR_EXTDLL );
		Cvar_RegisterVariable( (convar_t *)variable );
	}
}

/*
=============
pfnAlertMessage

=============
*/
static void pfnAlertMessage( ALERT_TYPE type, char *szFmt, ... ) FORMAT_CHECK( 2 );
static void GAME_EXPORT pfnAlertMessage( ALERT_TYPE type, char *szFmt, ... )
{
	char	buffer[2048];
	va_list	args;

	if( type == at_logged && svs.maxclients > 1 )
	{
		va_start( args, szFmt );
		Q_vsnprintf( buffer, sizeof( buffer ), szFmt, args );
		va_end( args );
		Log_Printf( "%s", buffer );
		return;
	}

	if( host_developer.value <= DEV_NONE )
		return;

	// g-cont: some mods have wrong aiconsole messages that crash the engine
	if( type == at_aiconsole && host_developer.value < DEV_EXTENDED )
		return;

	va_start( args, szFmt );
	Q_vsnprintf( buffer, sizeof( buffer ), szFmt, args );
	va_end( args );

#if XASH_GAMECUBE
	/* Per-frame game alerts ("Gibbed monster is thinking!", "Graph not
	 * ready!" / "Failed to reach target!!!" from every stuck monster) each go
	 * through OSReport, which in Dolphin is slow enough to drop a ride to
	 * ~15% speed.  Each distinct text (kept in a small ring, so alternating
	 * spam is caught too) prints twice; after that only every 512th repeat
	 * prints, with its count. */
	{
		static char ring[8][96];
		static unsigned counts[8], next;
		int i;

		for( i = 0; i < 8; i++ )
		{
			if( ring[i][0] && !Q_strncmp( buffer, ring[i], sizeof( ring[i] ) - 1 ))
				break;
		}
		if( i == 8 )
		{
			i = next++ & 7;
			Q_strncpy( ring[i], buffer, sizeof( ring[i] ));
			counts[i] = 0;
		}
		if( ++counts[i] > 2 )
		{
			if(( counts[i] & 511 ) == 0 )
				Con_DPrintf( "(alert repeated %u times) %s", counts[i], buffer );
			return;
		}
	}
#endif

	// check message for pass
	switch( type )
	{
	case at_notice:
		Con_Printf( S_NOTE "%s", buffer );
		break;
	case at_console:
		Con_Printf( "%s", buffer );
		break;
	case at_aiconsole:
		Con_DPrintf( "%s", buffer );
		break;
	case at_warning:
		Con_Printf( S_WARN "%s", buffer );
		break;
	case at_error:
		Con_Printf( S_ERROR "%s", buffer );
		break;
	}
}

/*
=============
pfnEngineFprintf

OBSOLETE, UNUSED
=============
*/
static void GAME_EXPORT pfnEngineFprintf( FILE *pfile, char *szFmt, ... )
{
}

/*
=============
pfnBuildSoundMsg

Customizable sound message
=============
*/
static void GAME_EXPORT pfnBuildSoundMsg( edict_t *pSource, int chan, const char *samp, float fvol, float attn, int fFlags, int pitch, int msg_dest, int msg_type, const float *pOrigin, edict_t *pSend )
{
	pfnMessageBegin( msg_dest, msg_type, pOrigin, pSend );
	SV_BuildSoundMsg( &sv.multicast, pSource, chan, samp, fvol * 255, attn, fFlags, pitch, pOrigin );
	pfnMessageEnd();
}

/*
=============
pfnPvAllocEntPrivateData

=============
*/
static void *GAME_EXPORT pfnPvAllocEntPrivateData( edict_t *pEdict, long cb )
{
	Assert( pEdict != NULL );

	SV_FreePrivateData( pEdict );

	if( cb > 0 )
	{
		size_t size = (cb + 15) & ~15;

		// a poke646 have memory corrupt in somewhere - this is trashed last sixteen bytes :(
#if XASH_GAMECUBE
		/* Soft-fail under GameCube map-load pressure. Mem_Calloc Host_Errors and
		 * -gcnewgame ClientPutInServer needs a recoverable miss so we can skip
		 * GetClassPtr linking against a NULL private block. */
		if( Sys_CheckParm( "-gcmap" ) || Sys_CheckParm( "-gcnewgame" )
			|| Sys_CheckParm( "-gcmenuplaystart" ) || GC_MapLoadMemoryOpt() )
		{
			qboolean used_fallback = false;

			/* Reserve a stable static block for the large CSoundEnt private
			 * object so sound-event tracking remains available under MEM1 load. */
			if( !pEdict->pvPrivateData
				&& ( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmenuplaystart" )
					|| Sys_CheckParm( "-gclistenserver" ))
				&& !gc_soundent_fallback_used
				&& NUM_FOR_EDICT( pEdict ) > svs.maxclients
				&& size >= 1800 && size <= sizeof( gc_soundent_private_fallback ))
			{
				memset( gc_soundent_private_fallback, 0, sizeof( gc_soundent_private_fallback ));
				pEdict->pvPrivateData = gc_soundent_private_fallback;
				gc_soundent_fallback_used = true;
				used_fallback = true;
				Con_Reportf( "Xash3D GameCube: G369 ent private data using static soundent fallback size=%zu edict=%d\n",
					size, NUM_FOR_EDICT( pEdict ));
			}
			/* Avoid libc malloc during map-load sessions. On c0a0 it stalled
			 * indefinitely when the fragmented MEM1 heap reached its tip. */
			/* Small map entities use the bounded private-data slab first. Reuse
			 * holes left by destroyed entities before requesting heap memory. */
			/* Prefer slab/overflow up through 2 KiB so GetClassPtr never sees
			 * NULL mid-construction when tip heap is empty (c1a1f ~entity 408). */
#if XASH_DODGC_NETWORK
			if( !pEdict->pvPrivateData && NUM_FOR_EDICT( pEdict ) > svs.maxclients && !Q_stricmp( SV_ClassName( pEdict ), "weaponbox" ))
			{
				if(( pEdict->pvPrivateData = SV_GCBoxPrivAlloc( size )) != NULL )
				{
					memset( pEdict->pvPrivateData, 0, size );
					used_fallback = true;
				}
				else if( gc_box_pool_misses++ == 0 )
					Con_Reportf( S_WARN "Xash3D GameCube: weapon box pool of %d is full, taking the slab or heap\n", GC_BOX_PRIV_SLOTS );
			}
#endif
			if( !pEdict->pvPrivateData && size <= 2048
#if XASH_DODGC_NETWORK
				&& !( SV_GCBoxStress() >= 1 && !Q_stricmp( SV_ClassName( pEdict ), "weaponbox" ))
#endif
				&& (( pEdict->pvPrivateData = SV_GCPrivateSlabAlloc( size )) != NULL
					|| ( pEdict->pvPrivateData = SV_GCPrivateOverflowAlloc( size )) != NULL ))
			{
				const int edict_index = NUM_FOR_EDICT( pEdict );
				memset( pEdict->pvPrivateData, 0, size );
				gc_ent_priv_slab_hits++;
				if( edict_index >= 0 && edict_index < MAX_EDICTS )
					gc_ent_priv_slab_size[edict_index] = (uint16_t)size;
				used_fallback = true;
				if( gc_ent_priv_slab_hits <= 3 || ( gc_ent_priv_slab_hits & 15 ) == 0 )
					Con_Reportf( "Xash3D GameCube: G330 ent private slab size=%zu edict=%d hits=%d used=%zu overflow=%zu\n",
						size, edict_index, gc_ent_priv_slab_hits, gc_ent_priv_slab_used, gc_ent_priv_overflow_used );
			}
			/* Never fall back to libc malloc here: tip MEM1 Q_malloc can
			 * spin forever once the heap is fragmented (c0a0 / c2a5f). Soft
			 * NULL lets SV_AllocPrivateData skip skippable classes. */
			if( !pEdict->pvPrivateData )
			{
				Con_Reportf( S_WARN "Xash3D GameCube: ent private slab+overflow miss size=%zu edict=%d classname=%s\n",
					size, NUM_FOR_EDICT( pEdict ), SV_ClassName( pEdict ));
			}
#if XASH_DODGC_NETWORK
			/* A non-essential entity (weapon box, gib, effect) that finds no block anywhere: the game constructs into a NULL pointer
			 * and hangs. Hand it a shared scratch block instead; SV_AllocPrivateData frees the edict again right after the
			 * constructor returns (the class is only ever created through that path). */
			if( !pEdict->pvPrivateData && NUM_FOR_EDICT( pEdict ) > svs.maxclients && size <= sizeof( gc_nonessential_scratch )
				&& SV_GCNonEssentialClass( SV_ClassName( pEdict )))
			{
				memset( gc_nonessential_scratch, 0, size );
				pEdict->pvPrivateData = gc_nonessential_scratch;
				used_fallback = true;
			}
#endif
			/* Player spawn must not return NULL — GetClassPtr crashes. Keep a
			 * static fallback for the single-player client edict under New Game. */
			if( !pEdict->pvPrivateData
				&& NUM_FOR_EDICT( pEdict ) == 1 && size <= sizeof( gc_player_private_fallback ))
			{
				memset( gc_player_private_fallback, 0, sizeof( gc_player_private_fallback ));
				pEdict->pvPrivateData = gc_player_private_fallback;
				used_fallback = true;
				Con_Reportf( "Xash3D GameCube: ent private data using static player fallback size=%zu\n",
					size );
			}
			if( pEdict->pvPrivateData )
			{
				if( !used_fallback )
					memset( pEdict->pvPrivateData, 0, size );
				/* Only reserved client edicts can host CBasePlayer. CSoundEnt is
				 * also larger than 1800 bytes and is commonly allocated on edict 2. */
				if( size >= 1800 && NUM_FOR_EDICT( pEdict ) >= 1
					&& NUM_FOR_EDICT( pEdict ) <= svs.maxclients )
				{
					extern edict_t *gc_hl_player_priv_edict;
					extern void *gc_hl_player_priv_ptr;
					gc_hl_player_priv_edict = pEdict;
					gc_hl_player_priv_ptr = pEdict->pvPrivateData;
				}
				if(( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmenuplaystart" )) && size >= 1024 )
					Con_Reportf( "Xash3D GameCube: ent private data malloc size=%zu edict=%d classname=%s\n",
						size, NUM_FOR_EDICT( pEdict ), SV_ClassName( pEdict ));
			}
			else
			{
				Con_Reportf( S_ERROR "Xash3D GameCube: ent private data malloc failed size=%zu edict=%d classname=%s\n",
					size, NUM_FOR_EDICT( pEdict ), SV_ClassName( pEdict ));
			}
		}
		else
#endif
			pEdict->pvPrivateData = Mem_Calloc( svgame.mempool, size );
	}

	return pEdict->pvPrivateData;
}

/*
=============
pfnPvEntPrivateData

we already have copy of this function in 'enginecallback.h' :-)
=============
*/
static void *GAME_EXPORT pfnPvEntPrivateData( edict_t *pEdict )
{
	if( pEdict )
		return pEdict->pvPrivateData;
	return NULL;
}


static struct str64_s
{
	size_t maxstringarray;
	qboolean allowdup;
	qboolean dynamic;
	char *staticstringarray;
	char *pstringarray;
	char *pstringarraystatic;
	char *pstringbase;
	char *poldstringbase;
	char *plast;
	size_t maxalloc;
	size_t numdups;
	size_t numoverflows;
	size_t totalalloc;
} str64 MAYBE_UNUSED;

/*
==================
SV_EmptyStringPool

Free strings on server stop. Reset string pointer on 64 bits
==================
*/
void SV_EmptyStringPool( qboolean clear_stats )
{
#if XASH_64BIT
	if( str64.dynamic ) // switch only after array fill (more space for multiplayer games)
	{
		str64.pstringbase = str64.pstringarray;
	}
	else
	{
		str64.pstringbase = str64.poldstringbase = str64.pstringarraystatic;
		str64.plast = str64.pstringbase + 1;
	}

	if( clear_stats )
	{
		str64.maxalloc = 0;
		str64.totalalloc = 0;
		str64.numdups = 0;
		str64.numoverflows = 0;
	}
#endif // !XASH_64BIT
#if XASH_GAMECUBE && !XASH_64BIT
	gc_string_arena_used = 0;
	if( clear_stats )
		gc_string_arena_overflows = 0;
#endif
}

/*
===============
SV_SetStringArrayMode

use different arrays on 64 bit platforms
set dynamic after complete server spawn
this helps not to lose strings that belongs to static game part
===============
*/
void SV_SetStringArrayMode( qboolean dynamic )
{
#if XASH_64BIT
	Con_Reportf( "%s(%d) %d\n", __func__, dynamic, str64.dynamic );

	if( dynamic == str64.dynamic )
		return;

	str64.dynamic = dynamic;

	SV_EmptyStringPool( false );
#endif // !XASH_64BIT
}

#if XASH_AMD64 && XASH_LINUX && !XASH_ANDROID
#define USE_MMAP 1
#include <sys/mman.h>
#endif

/*
==================
SV_AllocStringPool

alloc string pool on 32bit platforms
alloc string array near the server library on 64bit platforms if possible
alloc string array somewhere if not (SV_MakeString will not work. Always call SV_AllocString instead, or crash)
this case need patched game dll with SV_MakeString checking ptrdiff size
==================
*/
static void SV_AllocStringPool( void )
{
#if XASH_64BIT
	void *ptr = NULL;
	string lenstr;

	Con_Reportf( "%s()\n", __func__ );
	if( Sys_GetParmFromCmdLine( "-str64alloc", lenstr ))
	{
		str64.maxstringarray = Q_atoi( lenstr );
		if( str64.maxstringarray < 1024 || str64.maxstringarray >= INT_MAX )
			str64.maxstringarray = 65536 * ceil( GI->max_edicts / 1024.0f );
	}
	else str64.maxstringarray = 65536 * ceil( GI->max_edicts / 1024.0f );
	if( Sys_CheckParm( "-str64dup" ) )
		str64.allowdup = true;

#if USE_MMAP
	{
		uint flags;
		size_t pagesize = sysconf( _SC_PAGESIZE );
		int arrlen = (str64.maxstringarray * 2) & ~(pagesize - 1);
		void *base = svgame.dllFuncs.pfnGameInit;
		void *start = svgame.hInstance - arrlen;

#if defined(MAP_ANON)
		flags = MAP_ANON | MAP_PRIVATE;
#elif defined(MAP_ANONYMOUS)
		flags = MAP_ANONYMOUS | MAP_PRIVATE;
#endif

		while( start - base > INT_MIN )
		{
			void *mapptr = mmap((void*)((unsigned long)start & ~(pagesize - 1)), arrlen, PROT_READ | PROT_WRITE, flags, 0, 0 );
			if( mapptr && mapptr != (void*)-1 && mapptr - base > INT_MIN && mapptr - base < INT_MAX )
			{
				ptr = mapptr;
				break;
			}
			if( mapptr ) munmap( mapptr, arrlen );
			start -= arrlen;
		}

		if( !ptr )
		{
			start = base;
			while( start - base < INT_MAX )
			{
				void *mapptr = mmap((void*)((unsigned long)start & ~(pagesize - 1)), arrlen, PROT_READ | PROT_WRITE, flags, 0, 0 );
				if( mapptr && mapptr != (void*)-1  && mapptr - base > INT_MIN && mapptr - base < INT_MAX )
				{
					ptr = mapptr;
					break;
				}
				if( mapptr ) munmap( mapptr, arrlen );
				start += arrlen;
			}
		}


		if( ptr )
		{
			Con_Reportf( "%s: Allocated string array near the server library: %p %p\n", __func__, base, ptr );
		}
		else
		{
			Con_Reportf( "%s: Failed to allocate string array near the server library!\n", __func__ );
			ptr = str64.staticstringarray = Mem_Calloc( host.mempool, str64.maxstringarray * 2 );
		}
	}
#else // !USE_MMAP
	ptr = str64.staticstringarray = Mem_Calloc( host.mempool, str64.maxstringarray * 2 );
#endif // !USE_MMAP

	str64.pstringarray = ptr;
	str64.pstringarraystatic = (byte*)ptr + str64.maxstringarray;
	str64.pstringbase = str64.poldstringbase = ptr;
	str64.plast = (byte*)ptr + 1;
	svgame.globals->pStringBase = ptr;
#else // !XASH_64BIT
	svgame.globals->pStringBase = "";
#endif // !XASH_64BIT

#if XASH_GAMECUBE
	svgame.stringspool = Mem_AllocPoolExt( "Server Strings", MEM_SMALL_ALLOC_OPT );
#else
	svgame.stringspool = Mem_AllocPool( "Server Strings" );
#endif
}

static void SV_FreeStringPool( void )
{
#if XASH_64BIT
	Con_Reportf( "%s()\n", __func__ );

#if USE_MMAP
	if( str64.pstringarray != str64.staticstringarray )
		munmap( str64.pstringarray, (str64.maxstringarray * 2) & ~(sysconf( _SC_PAGESIZE ) - 1) );
	else
#endif // USE_MMAP
	{
		Mem_Free( str64.staticstringarray );
	}
#else // !XASH_64BIT
	Mem_FreePool( &svgame.stringspool );
#endif // !XASH_64BIT
}

/*
============
SV_ProcessString

Process newly allocated string
pass NULL pointer to dst to get required length incl. null terminator
============
*/
static uint SV_ProcessString( char *dst, const char *src )
{
	const char *p;
	uint i = 0;

	p = src;

	while( *p )
	{
		if( *p == '\\' )
		{
			char replace = 0;

			switch( p[1] )
			{
			case 'n': replace = '\n'; break;
			// GoldSrc doesn't replace these symbols
			// but old hack in pfnWriteString did
			case 'r': replace = '\r'; break;
			case 't': replace = '\t'; break;
			}

			if( replace )
			{
				if( dst )
					dst[i] = replace;
				i++;
				p += 2;
				continue;
			}
		}

		if( dst )
			dst[i] = *p;
		i++;
		p++;
	}

	// null terminator
	if( dst )
		dst[i] = '\0';
	i++;

	return i;
}

/*
=============
SV_AllocString

allocate new engine string
on 64bit platforms find in array string if deduplication enabled (default)
if not found, add to array
use -str64dup to disable deduplication, -str64alloc to set array size
=============
*/
string_t GAME_EXPORT SV_AllocString( const char *szValue )
{
#if XASH_GAMECUBE && !XASH_64BIT
	/* Classnames/model names recur throughout retail maps. A separate heap
	 * allocation per occurrence exhausted Server Strings during c5a1 spawn.
	 * Escaped values still take the normal normalization path below. */
	if( !svgame.physFuncs.pfnAllocString && !strchr( szValue, '\\' ))
	{
		const char *existing = Mem_FindPoolString( svgame.stringspool, szValue );
		size_t i;

		if( existing )
			return existing - svgame.globals->pStringBase;
		for( i = 0; gc_string_arena && i < gc_string_arena_used; )
		{
			const char *s = &gc_string_arena[i];
			size_t slen = Q_strlen( s ) + 1;

			if( !Q_strcmp( s, szValue ))
				return s - svgame.globals->pStringBase;
			i += slen ? slen : 1;
		}
	}
#endif
	uint len = SV_ProcessString( NULL, szValue );
	char *processed_string = NULL;
	char *dupe_string = NULL;
	qboolean found_dupe = false;

	(void)dupe_string;
	(void)found_dupe;
#if XASH_GAMECUBE && !XASH_64BIT
	/* Prefer the BSS arena whenever tip MEM1 is already thin. Mem_Calloc →
	 * Q_malloc can spin forever on a fragmented heap before soft-NULL
	 * (c2a5e hung at entity 256 path_track after reclaim with ~13 KiB free). */
	if( GC_MapLoadMemoryOpt() && GC_MemHeapFreeBytes() < ( 48u * 1024u ) && len <= 512 )
	{
		char temp[512];
		uint use_len = len;

		if( use_len > sizeof( temp ))
			use_len = sizeof( temp );
		memset( temp, 0, use_len );
		SV_ProcessString( temp, szValue );
		processed_string = GC_StringArenaAlloc( temp, (uint)( Q_strlen( temp ) + 1 ));
		if( processed_string )
			return processed_string - svgame.globals->pStringBase;
	}
#endif
	processed_string = Mem_Calloc( svgame.stringspool, len );
	if( !processed_string )
	{
#if XASH_GAMECUBE && !XASH_64BIT
		/* Tip soft-NULL after reclaim — stage into BSS arena (c1a1f 14-byte
		 * Host_Error, hardware 20261104). Process into a stack temp first. */
		{
			char temp[512];
			uint use_len = len;

			if( use_len > sizeof( temp ))
				use_len = sizeof( temp );
			memset( temp, 0, use_len );
			SV_ProcessString( temp, szValue );
			processed_string = GC_StringArenaAlloc( temp, (uint)( Q_strlen( temp ) + 1 ));
			if( processed_string )
			{
				Con_Reportf( "Xash3D GameCube: AllocString arena fallback '%s' len=%u used=%zu\n",
					temp, (uint)( Q_strlen( temp ) + 1 ), gc_string_arena_used );
				return processed_string - svgame.globals->pStringBase;
			}
			Host_Error( "%s: unable to allocate %u bytes for server string '%s'\n", __func__, len, szValue );
		}
#elif XASH_GAMECUBE
		Host_Error( "%s: unable to allocate %u bytes for server string '%s'\n", __func__, len, szValue );
#endif
		return 0;
	}

	SV_ProcessString( processed_string, szValue );

	if( svgame.physFuncs.pfnAllocString != NULL )
	{
		string_t i = svgame.physFuncs.pfnAllocString( processed_string );
		Mem_Free( processed_string );
		return i;
	}

#if XASH_64BIT
	if( !str64.allowdup )
	{
		for( dupe_string = str64.poldstringbase + 1; dupe_string < str64.plast; dupe_string += Q_strlen( dupe_string ) + 1 )
		{
			if( !Q_strcmp( dupe_string, processed_string ))
			{
				found_dupe = true;
				break;
			}
		}
	}

	if( !found_dupe )
	{
		if( str64.plast - str64.poldstringbase + len + 1 > str64.maxstringarray )
		{
			str64.plast = str64.pstringbase + 1;
			str64.poldstringbase = str64.pstringbase;
			str64.numoverflows++;
		}

		//MsgDev( D_NOTE, "SV_AllocString: %ld %s\n", str64.plast - svgame.globals->pStringBase, processed_string );
		Q_strncpy( str64.plast, processed_string, str64.maxstringarray - (str64.plast - str64.poldstringbase) );
		str64.totalalloc += len;

		dupe_string = str64.plast;
		str64.plast += len;
	}
	else
	{
		str64.numdups++;
		//MsgDev( D_NOTE, "SV_AllocString: dup %ld %s\n", dupe_string - svgame.globals->pStringBase, processed_string );
	}

	if( dupe_string - str64.pstringarray > str64.maxalloc )
		str64.maxalloc = dupe_string - str64.pstringarray;

	Mem_Free( processed_string );

	return dupe_string - svgame.globals->pStringBase;
#else // !XASH_64BIT
	return processed_string - svgame.globals->pStringBase;
#endif // !XASH_64BIT
}

void SV_PrintStr64Stats_f( void )
{
#if XASH_64BIT
	Con_Printf( "====================\n" );
	Con_Printf( "64 bit string pool statistics\n" );
	Con_Printf( "====================\n" );
	Con_Printf( "string array size: %zu\n", str64.maxstringarray );
	Con_Printf( "total alloc %zu\n", str64.totalalloc );
	Con_Printf( "maximum array usage: %zu\n", str64.maxalloc );
	Con_Printf( "overflow counter: %zu\n", str64.numoverflows );
	Con_Printf( "dup string counter: %zu\n", str64.numdups );
#else // !XASH_64BIT
	Con_Printf( "Not implemented\n" );
#endif // !XASH_64BIT
}

/*
=============
SV_MakeString

make constant string
=============
*/
string_t SV_MakeString( const char *szValue )
{
	if( svgame.physFuncs.pfnMakeString != NULL )
		return svgame.physFuncs.pfnMakeString( szValue );
#if XASH_64BIT
	{
		long long ptrdiff = szValue - svgame.globals->pStringBase;
		if( ptrdiff > INT_MAX || ptrdiff < INT_MIN )
			return SV_AllocString(szValue);
		else
			return (int)ptrdiff;
	}
#else // !XASH_64BIT
	return szValue - svgame.globals->pStringBase;
#endif // !XASH_64BIT
}

/*
=============
SV_GetString

=============
*/
const char *GAME_EXPORT SV_GetString( string_t iString )
{
	if( svgame.physFuncs.pfnGetString != NULL )
		return svgame.physFuncs.pfnGetString( iString );
	return (svgame.globals->pStringBase + iString);
}

/*
=============
pfnGetVarsOfEnt

=============
*/
static entvars_t *GAME_EXPORT pfnGetVarsOfEnt( edict_t *pEdict )
{
	if( pEdict )
		return &pEdict->v;
	return NULL;
}

/*
=============
pfnPEntityOfEntOffset

=============
*/
static edict_t *GAME_EXPORT pfnPEntityOfEntOffset( int iEntOffset )
{
	return (edict_t *)((byte *)svgame.edicts + iEntOffset);
}

/*
=============
pfnEntOffsetOfPEntity

=============
*/
static int GAME_EXPORT pfnEntOffsetOfPEntity( const edict_t *pEdict )
{
	return (byte *)pEdict - (byte *)svgame.edicts;
}

/*
=============
pfnIndexOfEdict

=============
*/
int GAME_EXPORT pfnIndexOfEdict( const edict_t *pEdict )
{
	if( !pEdict ) return 0; // world ?

	int number = NUM_FOR_EDICT( pEdict );
	if( number < 0 || number > GI->max_edicts )
		Host_Error( "bad entity number %d\n", number );
	return number;
}

/*
=============
pfnPEntityOfEntIndex

=============
*/
static edict_t *pfnPEntityOfEntIndexBroken( int iEntIndex )
{
	// have to be bug-compatible with GoldSrc in this function
	return SV_PEntityOfEntIndex( iEntIndex, false );
}

/*
=============
pfnPEntityOfEntIndexAllEntities

=============
*/
static edict_t *GAME_EXPORT pfnPEntityOfEntIndexAllEntities( int iEntIndex )
{
	return SV_PEntityOfEntIndex( iEntIndex, true );
}

/*
=============
pfnFindEntityByVars

debug thing
=============
*/
static edict_t *GAME_EXPORT pfnFindEntityByVars( entvars_t *pvars )
{
	// don't pass invalid arguments
	if( !pvars ) return NULL;

	for( int i = 0; i < GI->max_edicts; i++ )
	{
		edict_t *pEdict = SV_EdictNum( i );

		// g-cont: we should compare pointers
		if( &pEdict->v == pvars )
			return pEdict; // found it
	}

	return NULL;
}

/*
=============
pfnGetModelPtr

returns pointer to a studiomodel
=============
*/
static void *pfnGetModelPtr( edict_t *pEdict )
{
	model_t	*mod;

	if( !SV_IsValidEdict( pEdict ))
		return NULL;

	mod = SV_ModelHandle( pEdict->v.modelindex );
	return Mod_StudioExtradata( mod );
}

/*
=============
SV_SendUserReg

=============
*/
void SV_SendUserReg( sizebuf_t *msg, sv_user_message_t *user )
{
	MSG_BeginServerCmd( msg, svc_usermessage );
	MSG_WriteByte( msg, user->number );
	MSG_WriteWord( msg, (word)user->size );
	MSG_WriteString( msg, user->name );
}

/*
=============
pfnRegUserMsg

=============
*/
static int GAME_EXPORT pfnRegUserMsg( const char *pszName, int iSize )
{
	int	i;

	if( COM_StringEmptyOrNULL( pszName ))
		return svc_bad;

	if( Q_strlen( pszName ) >= sizeof( svgame.msg[0].name ))
	{
		Con_Printf( S_ERROR "%s: too long name %s\n", __func__, pszName );
		return svc_bad; // force error
	}

	if( iSize > MAX_USERMSG_LENGTH )
	{
		Con_Printf( S_ERROR "%s: %s has too big size %i\n", __func__, pszName, iSize );
		return svc_bad; // force error
	}

	// make sure what size inrange
	iSize = bound( -1, iSize, MAX_USERMSG_LENGTH );

	// message 0 is reserved for svc_bad
	for( i = 1; i < MAX_USER_MESSAGES && svgame.msg[i].name[0]; i++ )
	{
		// see if already registered
		if( !Q_strcmp( svgame.msg[i].name, pszName ))
			return svgame.msg[i].number;
	}

	if( i == MAX_USER_MESSAGES )
	{
		Con_Printf( S_ERROR "%s: user messages limit exceeded\n", __func__ );
		return svc_bad;
	}

	// register new message
	Q_strncpy( svgame.msg[i].name, pszName, sizeof( svgame.msg[i].name ));
	svgame.msg[i].number = svc_lastmsg + i;
	svgame.msg[i].size = iSize;

	if( sv.state == ss_active )
	{
		// tell the client about new user message
		SV_SendUserReg( &sv.multicast, &svgame.msg[i] );
		SV_Multicast( MSG_ALL, NULL, NULL, false, false );
	}

	return svgame.msg[i].number;
}

/*
=============
pfnAnimationAutomove

OBSOLETE, UNUSED
=============
*/
static void GAME_EXPORT pfnAnimationAutomove( const edict_t* pEdict, float flTime )
{
}

/*
=============
pfnGetBonePosition

=============
*/
static void GAME_EXPORT pfnGetBonePosition( const edict_t* pEdict, int iBone, float *rgflOrigin, float *rgflAngles )
{
	if( !SV_IsValidEdict( pEdict ))
		return;
	Mod_GetBonePosition( pEdict, iBone, rgflOrigin, rgflAngles );
}

/*
=============
pfnFunctionFromName

=============
*/
static void *GAME_EXPORT pfnFunctionFromName( const char *pName )
{
	return COM_FunctionFromName_SR( svgame.hInstance, pName );
}

/*
=============
pfnNameForFunction

=============
*/
static const char *GAME_EXPORT pfnNameForFunction( void *function )
{
	return COM_NameForFunction( svgame.hInstance, function );
}

/*
=============
pfnClientPrintf

=============
*/
static void GAME_EXPORT pfnClientPrintf( edict_t* pEdict, PRINT_TYPE ptype, const char *szMsg )
{
	sv_client_t	*client;

	if(( client = SV_ClientFromEdict( pEdict, false )) == NULL )
	{
		Con_Printf( "tried to sprint to a non-client\n" );
		return;
	}

	if( FBitSet( client->flags, FCL_FAKECLIENT ))
		return;

	switch( ptype )
	{
	case print_console:
	case print_chat:
		SV_ClientPrintf( client, "%s", szMsg );
		break;
	case print_center:
		MSG_BeginServerCmd( &client->netchan.message, svc_centerprint );
		MSG_WriteString( &client->netchan.message, szMsg );
		break;
	}
}

/*
=============
pfnServerPrint

print to the server console
=============
*/
static void GAME_EXPORT pfnServerPrint( const char *szMsg )
{
	if( FBitSet( host.features, ENGINE_QUAKE_COMPATIBLE ))
		SV_BroadcastPrintf( NULL, "%s", szMsg );
	else Con_Printf( "%s", szMsg );
}

/*
=============
pfnGetAttachment

=============
*/
static void GAME_EXPORT pfnGetAttachment( const edict_t *pEdict, int iAttachment, float *rgflOrigin, float *rgflAngles )
{
	if( !SV_IsValidEdict( pEdict ))
		return;
	Mod_StudioGetAttachment( pEdict, iAttachment, rgflOrigin, rgflAngles );
}

/*
=============
pfnCrosshairAngle

=============
*/
static void GAME_EXPORT pfnCrosshairAngle( const edict_t *pClient, float pitch, float yaw )
{
	sv_client_t	*client;

	if(( client = SV_ClientFromEdict( pClient, true )) == NULL )
		return;

	// fakeclients ignores it silently
	if( FBitSet( client->flags, FCL_FAKECLIENT ))
		return;

	if( pitch > 180.0f ) pitch -= 360;
	if( pitch < -180.0f ) pitch += 360;
	if( yaw > 180.0f ) yaw -= 360;
	if( yaw < -180.0f ) yaw += 360;

	MSG_BeginServerCmd( &client->netchan.message, svc_crosshairangle );
	MSG_WriteChar( &client->netchan.message, pitch * 5 );
	MSG_WriteChar( &client->netchan.message, yaw * 5 );
}

/*
=============
pfnSetView

=============
*/
static void GAME_EXPORT pfnSetView( const edict_t *pClient, const edict_t *pViewent )
{
	sv_client_t	*client;
	int		viewEnt;

	if( !SV_IsValidEdict( pClient ))
		return;

	if(( client = SV_ClientFromEdict( pClient, false )) == NULL )
	{
		Con_Printf( S_ERROR "%s: not a client!\n", __func__ );
		return;
	}

	if( !SV_IsValidEdict( pViewent ) || pClient == pViewent )
		client->pViewEntity = NULL; // just reset viewentity
	else client->pViewEntity = (edict_t *)pViewent;

	// fakeclients ignore to send client message (but can see into the trigger_camera through the PVS)
	if( FBitSet( client->flags, FCL_FAKECLIENT ))
		return;

	if( client->pViewEntity )
		viewEnt = NUM_FOR_EDICT( client->pViewEntity );
	else viewEnt = NUM_FOR_EDICT( client->edict );

	MSG_BeginServerCmd( &client->netchan.message, svc_setview );
	MSG_WriteWord( &client->netchan.message, viewEnt );
}

/*
=============
pfnStaticDecal

=============
*/
static void GAME_EXPORT pfnStaticDecal( const float *origin, int decalIndex, int entityIndex, int modelIndex )
{
	SV_CreateDecal( &sv.signon, origin, decalIndex, entityIndex, modelIndex, FDECAL_PERMANENT, 1.0f );
}

/*
=============
pfnIsDedicatedServer

=============
*/
static int GAME_EXPORT pfnIsDedicatedServer( void )
{
	return Host_IsDedicated();
}

/*
=============
pfnGetPlayerWONId

OBSOLETE, UNUSED
=============
*/
static uint GAME_EXPORT pfnGetPlayerWONId( edict_t *e )
{
	return (uint)-1;
}

/*
=============
pfnIsMapValid

vaild map must contain one info_player_deatchmatch
=============
*/
int GAME_EXPORT pfnIsMapValid( char *filename )
{
	uint	flags = SV_MapIsValid( filename, NULL );

	if( FBitSet( flags, MAP_IS_EXIST ))
		return true;
	return false;
}

/*
=============
pfnCvar_RegisterEngineVariable

use with precaution: this cvar will NOT unlinked
after game.dll is unloaded
=============
*/
static void GAME_EXPORT pfnCvar_RegisterEngineVariable( cvar_t *variable )
{
	Cvar_RegisterVariable( (convar_t *)variable );
}

/*
=============
pfnFadeClientVolume

=============
*/
static void GAME_EXPORT pfnFadeClientVolume( const edict_t *pEdict, int fadePercent, int fadeOutSeconds, int holdTime, int fadeInSeconds )
{
	sv_client_t	*cl;

	if(( cl = SV_ClientFromEdict( pEdict, true )) == NULL )
		return;

	if( FBitSet( cl->flags, FCL_FAKECLIENT ))
		return;

	MSG_BeginServerCmd( &cl->netchan.message, svc_soundfade );
	MSG_WriteByte( &cl->netchan.message, fadePercent );
	MSG_WriteByte( &cl->netchan.message, holdTime );
	MSG_WriteByte( &cl->netchan.message, fadeOutSeconds );
	MSG_WriteByte( &cl->netchan.message, fadeInSeconds );
}

/*
=============
pfnSetClientMaxspeed

fakeclients can be changed speed to
=============
*/
static void GAME_EXPORT pfnSetClientMaxspeed( const edict_t *pEdict, float fNewMaxspeed )
{
	sv_client_t	*cl;

	// not spawned clients allowed
	if(( cl = SV_ClientFromEdict( pEdict, false )) == NULL )
		return;

	// GoldSrc doesn't bound the value to the movevar here
	{
		float limit = svgame.movevars.maxspeed;

		/* The game sets client maxspeed at spawn; on the GameCube listen
		 * route that can run before SV_UpdateMovevars( true ) fills
		 * movevars, and bounding by 0 froze every player (ceres 2b22b9b:
		 * bots and the human at maxspeed=0). Fall back to the cvar. */
		if( limit <= 0.0f )
			limit = Cvar_VariableValue( "sv_maxspeed" );
		if( limit > 0.0f )
			fNewMaxspeed = bound( -limit, fNewMaxspeed, limit );
	}

	// There isn't any reference to "maxspd" anywhere except some commented-out code in SDK
	Info_SetValueForKeyf( cl->physinfo, "maxspd", MAX_INFO_STRING, "%.f", fNewMaxspeed );

	// cl->edict is NULL once the client has dropped, but game dlls (e.g. Marine Bot)
	// may still call this for its edict, so write to the edict we've been given
	((edict_t *)pEdict)->v.maxspeed = fNewMaxspeed;
}

/*
=============
pfnRunPlayerMove

=============
*/
static void GAME_EXPORT pfnRunPlayerMove( edict_t *pClient, const float *viewangles, float fmove, float smove, float upmove, word buttons, byte impulse, byte msec )
{
	sv_client_t	*cl, *oldcl;
	uint		seed;

	if(( cl = SV_ClientFromEdict( pClient, true )) == NULL )
		return;

	if( !FBitSet( cl->flags, FCL_FAKECLIENT ))
		return; // only fakeclients allows

	oldcl = sv.current_client;

	sv.current_client = SV_ClientFromEdict( pClient, true );
	sv.current_client->timebase = (sv.time + sv.frametime) - ((double)msec / 1000.0);

	usercmd_t cmd =
	{
		.viewangles = Vec3( viewangles ),
		.forwardmove = fmove,
		.sidemove = smove,
		.upmove = upmove,
		.buttons = buttons,
		.impulse = impulse,
		.msec = msec,
	};

	seed = COM_RandomLong( 0, 0x7fffffff ); // full range

	SV_RunCmd( cl, &cmd, seed );

	cl->lastcmd = cmd;
	sv.current_client = oldcl;
}

/*
=============
pfnNumberOfEntities

returns actual entity count
=============
*/
int GAME_EXPORT pfnNumberOfEntities( void )
{
	int	total = 0;

	for( int i = 0; i < svgame.numEntities; i++ )
	{
		if( svgame.edicts[i].free )
			continue;
		total++;
	}

	return total;
}

/*
=============
pfnGetInfoKeyBuffer

=============
*/
static char *GAME_EXPORT pfnGetInfoKeyBuffer( edict_t *e )
{
	sv_client_t	*cl;

	// NULL passes localinfo
	if( !SV_IsValidEdict( e ))
		return svs.localinfo;

	// world passes serverinfo
	if( e == svgame.edicts )
		return svs.serverinfo;

	// userinfo for specified edict
	if(( cl = SV_ClientFromEdict( e, false )) != NULL )
		return cl->userinfo;

	return (char*)""; // assume error
}

/*
=============
pfnSetValueForKey

=============
*/
static void GAME_EXPORT pfnSetValueForKey( char *infobuffer, char *key, char *value )
{
	if( infobuffer == svs.localinfo )
		Info_SetValueForStarKey( infobuffer, key, value, MAX_LOCALINFO_STRING );
	else if( infobuffer == svs.serverinfo )
		Info_SetValueForStarKey( infobuffer, key, value, MAX_SERVERINFO_STRING );
	else Con_Printf( S_ERROR "can't set client keys with SetValueForKey\n" );
}

/*
=============
pfnSetClientKeyValue

=============
*/
static void GAME_EXPORT pfnSetClientKeyValue( int clientIndex, char *infobuffer, char *key, char *value )
{
	sv_client_t	*cl;

	if( infobuffer == svs.localinfo || infobuffer == svs.serverinfo )
		return;

	clientIndex -= 1;

	if( !svs.clients || clientIndex < 0 || clientIndex >= svs.maxclients )
		return;

	// value not changed?
	if( !Q_strcmp( Info_ValueForKey( infobuffer, key ), value ))
		return;

	cl = &svs.clients[clientIndex];

	Info_SetValueForStarKey( infobuffer, key, value, MAX_INFO_STRING );
	SetBits( cl->flags, FCL_RESEND_USERINFO );
	cl->next_sendinfotime = 0.0;	// send immediately
}

/*
=============
pfnGetPhysicsKeyValue

=============
*/
static const char *GAME_EXPORT pfnGetPhysicsKeyValue( const edict_t *pClient, const char *key )
{
	sv_client_t	*cl;

	// pfnUserInfoChanged passed
	if(( cl = SV_ClientFromEdict( pClient, false )) == NULL )
	{
		Con_Printf( S_ERROR "%s: tried to a non-client!\n", __func__ );
		return "";
	}

	return Info_ValueForKey( cl->physinfo, key );
}

/*
=============
pfnSetPhysicsKeyValue

=============
*/
static void GAME_EXPORT pfnSetPhysicsKeyValue( const edict_t *pClient, const char *key, const char *value )
{
	sv_client_t	*cl;

	// pfnUserInfoChanged passed
	if(( cl = SV_ClientFromEdict( pClient, false )) == NULL )
	{
		Con_Printf( S_ERROR "%s: tried to a non-client!\n", __func__ );
		return;
	}

	Info_SetValueForKey( cl->physinfo, key, value, MAX_INFO_STRING );
}

/*
=============
pfnGetPhysicsInfoString

=============
*/
static const char *GAME_EXPORT pfnGetPhysicsInfoString( const edict_t *pClient )
{
	sv_client_t	*cl;

	// pfnUserInfoChanged passed
	if(( cl = SV_ClientFromEdict( pClient, false )) == NULL )
	{
		Con_Printf( S_ERROR "%s: tried to a non-client!\n", __func__ );
		return "";
	}

	return cl->physinfo;
}

/*
=============
pfnPrecacheEvent

register or returns already registered event id
a type of event is ignored at this moment
=============
*/
static word GAME_EXPORT pfnPrecacheEvent( int type, const char *psz )
{
	return (word)SV_EventIndex( psz );
}

/*
=============
pfnPlaybackEvent

=============
*/
void GAME_EXPORT SV_PlaybackEventFull( int flags, const edict_t *pInvoker, word eventindex, float delay, float *origin,
	float *angles, float fparam1, float fparam2, int iparam1, int iparam2, int bparam1, int bparam2 )
{
	sv_client_t	*cl;
	event_state_t	*es;
	event_args_t	args;
	event_info_t	*ei = NULL;
	int		j, bestslot;
	int		invokerIndex;
	byte		*mask = NULL;
	vec3_t		pvspoint;

	if( FBitSet( flags, FEV_CLIENT ))
		return;	// someone stupid joke

	// first check event for out of bounds
	if( eventindex < 1 || eventindex >= MAX_EVENTS )
	{
#if XASH_GAMECUBE
		if( Sys_CheckParm( "-gcfullphysics" ))
			Con_Reportf( "Xash3D GameCube: G121 PlaybackEvent invalid eventindex=%u flags=0x%x\n",
				(unsigned)eventindex, flags );
#endif
		Con_Printf( S_ERROR "%s: invalid eventindex %i\n", __func__, eventindex );
		return;
	}

	// check event for precached
	if( COM_StringEmptyOrNULL( sv.event_precache[eventindex] ))
	{
#if XASH_GAMECUBE
		if( Sys_CheckParm( "-gcfullphysics" ))
			Con_Reportf( "Xash3D GameCube: G121 PlaybackEvent not precached index=%u\n",
				(unsigned)eventindex );
#endif
		Con_Printf( S_ERROR "%s: event %i was not precached\n", __func__, eventindex );
		return;
	}

	memset( &args, 0, sizeof( args ));

	if( origin && !VectorIsNull( origin ))
	{
		VectorCopy( origin, args.origin );
		args.flags |= FEVENT_ORIGIN;
	}

	if( angles && !VectorIsNull( angles ))
	{
		VectorCopy( angles, args.angles );
		args.flags |= FEVENT_ANGLES;
	}

	// copy other parms
	args.fparam1 = fparam1;
	args.fparam2 = fparam2;
	args.iparam1 = iparam1;
	args.iparam2 = iparam2;
	args.bparam1 = bparam1;
	args.bparam2 = bparam2;

	VectorClear( pvspoint );

	if( SV_IsValidEdict( pInvoker ))
	{
		// add the view_ofs to avoid problems with crossed contents line
		VectorAdd( pInvoker->v.origin, pInvoker->v.view_ofs, pvspoint );
		args.entindex = invokerIndex = NUM_FOR_EDICT( pInvoker );

		// g-cont. allow 'ducking' param for all entities
		args.ducking = FBitSet( pInvoker->v.flags, FL_DUCKING ) ? true : false;

		// this will be send only for reliable event
		if( !FBitSet( args.flags, FEVENT_ORIGIN ))
			VectorCopy( pInvoker->v.origin, args.origin );

		// this will be send only for reliable event
		if( !FBitSet( args.flags, FEVENT_ANGLES ))
			VectorCopy( pInvoker->v.angles, args.angles );
	}
	else
	{
		VectorCopy( args.origin, pvspoint );
		args.entindex = 0;
		invokerIndex = -1;
	}

	if( !FBitSet( flags, FEV_GLOBAL ) && VectorIsNull( pvspoint ))
	{
		Con_DPrintf( S_ERROR "%s: not a FEV_GLOBAL event missing origin. Ignored.\n", sv.event_precache[eventindex] );
		return;
	}

	// check event for some user errors
	if( FBitSet( flags, FEV_NOTHOST|FEV_HOSTONLY ))
	{
		if( !SV_ClientFromEdict( pInvoker, true ))
		{
			const char *ev_name = sv.event_precache[eventindex];

			if( FBitSet( flags, FEV_NOTHOST ))
			{
				Con_DPrintf( S_WARN "%s: specified FEV_NOTHOST when invoker not a client\n", ev_name );
				ClearBits( flags, FEV_NOTHOST );
			}

			if( FBitSet( flags, FEV_HOSTONLY ))
			{
				Con_DPrintf( S_WARN "%s: specified FEV_HOSTONLY when invoker not a client\n", ev_name );
				ClearBits( flags, FEV_HOSTONLY );
			}
		}
	}

	SetBits( flags, FEV_SERVER );		// it's a server event!
	if( delay < 0.0f ) delay = 0.0f;	// fixup negative delays

	// setup pvs cluster for invoker
	if( !FBitSet( flags, FEV_GLOBAL ))
	{
		Mod_FatPVS( pvspoint, FATPHS_RADIUS, fatphs, world.fatbytes, false, ( svs.maxclients == 1 ), true );
		mask = fatphs; // using the FatPVS like a PHS
	}

	// process all the clients
	cl = svs.clients;
	for( int slot = 0; slot < svs.maxclients; slot++, cl++ )
	{
		if( cl->state != cs_spawned || !cl->edict || FBitSet( cl->flags, FCL_FAKECLIENT ))
			continue;

		if( SV_IsValidEdict( pInvoker ) && !SV_CheckGroupTrace( pInvoker, cl->edict ))
			continue;

		if( SV_IsValidEdict( pInvoker ))
		{
#if XASH_GAMECUBE
			/* G121: lean FatPVS/PHS after changelevel can exclude the local
			 * shooter; always deliver the invoker's own weapon events. */
			if( cl->edict != pInvoker && !SV_CheckClientVisiblity( cl, mask ))
				continue;
#else
			if( !SV_CheckClientVisiblity( cl, mask ))
				continue;
#endif
		}

		// a1ba: GoldSrc never cleans up host_client pointer (similar to sv.current_client)
		// so it's always points at some client and in singleplayer this check always succeedes
		// in Xash, however, sv.current_client might be reset and set to NULL
		// this is especially dangerous when weapons play events in Think functions
		//
		// IMHO, it doesn't make sense to me to compare it against current client when we have
		// invoker edict pointer but to preserve behaviour check for them both
		//
		// if it breaks some mods, probably sv.current_client semantics must be reworked to match GoldSrc
#if XASH_GAMECUBE
		/* G121: deliver FEV_NOTHOST weapon events to the local client so
		 * EV_FireGlock can play stock pl_gun3 through the standard path
		 * (client weapon-event prediction is not proven under MEM1 yet). */
		if( FBitSet( flags, FEV_NOTHOST ) && ( cl == sv.current_client || cl->edict == pInvoker )
			&& FBitSet( cl->flags, FCL_LOCAL_WEAPONS ) && !Sys_CheckParm( "-gcfullphysics" ))
			continue;
#else
		if( FBitSet( flags, FEV_NOTHOST ) && ( cl == sv.current_client || cl->edict == pInvoker ) && FBitSet( cl->flags, FCL_LOCAL_WEAPONS ))
			continue;	// will be played on client side
#endif

		if( FBitSet( flags, FEV_HOSTONLY ) && cl->edict != pInvoker )
			continue;	// sending only to invoker

		// all checks passed, send the event
#if XASH_GAMECUBE
		if( Sys_CheckParm( "-gcfullphysics" ))
			CL_GCRelinkEventHooks();
		if( Sys_CheckParm( "-gcfullphysics" ) && eventindex > 0 )
		{
			static qboolean gc_g121_event_logged;
			const char *evname = sv.event_precache[eventindex];

			if( !gc_g121_event_logged )
			{
				gc_g121_event_logged = true;
				Con_Reportf( "Xash3D GameCube: G121 PlaybackEvent deliver index=%u name=%s flags=0x%x client=%d\n",
					(unsigned)eventindex, evname ? evname : "(null)", flags,
					cl ? (int)( cl - svs.clients ) : -1 );
			}
		}
#endif
		// reliable event
		if( FBitSet( flags, FEV_RELIABLE ))
		{
			// skipping queue, write direct into reliable datagram
			SV_PlaybackReliableEvent( &cl->netchan.message, eventindex, delay, &args );
			continue;
		}

		// unreliable event (stores in queue)
		es = &cl->events;
		bestslot = -1;

		if( FBitSet( flags, FEV_UPDATE ))
		{
			for( j = 0; j < MAX_EVENT_QUEUE; j++ )
			{
				ei = &es->ei[j];

				if( ei->index == eventindex && invokerIndex != -1 && invokerIndex == ei->entity_index )
				{
					bestslot = j;
					break;
				}
			}
		}

		if( bestslot == -1 )
		{
			for( j = 0; j < MAX_EVENT_QUEUE; j++ )
			{
				ei = &es->ei[j];

				if( ei->index == 0 )
				{
					// found an empty slot
					bestslot = j;
					break;
				}
			}
		}

		// no slot found for this player, oh well
		if( bestslot == -1 ) continue;

		// add event to queue
		ei->index = eventindex;
		ei->fire_time = delay;
		ei->entity_index = invokerIndex;
		ei->packet_index = -1;
		ei->flags = flags;
		ei->args = args;
	}
}

/*
=============
pfnGetCurrentPlayer

=============
*/
static int GAME_EXPORT pfnGetCurrentPlayer( void )
{
	int	idx = sv.current_client - svs.clients;

	if( idx < 0 || idx >= svs.maxclients )
		return -1;
	return idx;
}

/*
=============
pfnSetFatPVS

The client will interpolate the view position,
so we can't use a single PVS point
=============
*/
static byte *GAME_EXPORT pfnSetFatPVS( const float *org )
{
	static byte fatpvs[(MAX_MAP_LEAFS+7)/8];
	qboolean	fullvis = false, merge = false;

	if( !sv.worldmodel->visdata || sv_novis.value || !org || CL_DisableVisibility( ))
		fullvis = true;

	if( FBitSet( sv.hostflags, SVF_MERGE_VISIBILITY ))
		merge = true;

	Mod_FatPVS( org, FATPVS_RADIUS, fatpvs, world.fatbytes, merge, fullvis, false );

	return fatpvs;
}

/*
=============
pfnSetFatPHS

The client will interpolate the hear position,
so we can't use a single PHS point
=============
*/
static byte *GAME_EXPORT pfnSetFatPAS( const float *org )
{
	qboolean	fullvis = false, merge = false;

	if( !sv.worldmodel->visdata || sv_novis.value || !org || CL_DisableVisibility( ))
		fullvis = true;

	if( FBitSet( sv.hostflags, SVF_MERGE_VISIBILITY ))
		merge = true;

	Mod_FatPVS( org, FATPHS_RADIUS, fatphs, world.fatbytes, merge, fullvis, true );

	return fatphs;
}

/*
=============
Mod_HeadnodeVisible
=============
*/
static qboolean Mod_HeadnodeVisible( model_t *mod, mnode_t *node, const byte *visbits, int *lastleaf )
{
	if( !node || node->contents == CONTENTS_SOLID )
		return false;

	if( node->contents < 0 )
	{
		if( !CHECKVISBIT( visbits, ((mleaf_t *)node)->cluster ))
			return false;

		if( lastleaf )
			*lastleaf = ((mleaf_t *)node)->cluster;
		return true;
	}

	if( Mod_HeadnodeVisible( mod, node_child( node, 0, mod ), visbits, lastleaf ))
		return true;

	if( Mod_HeadnodeVisible( mod, node_child( node, 1, mod ), visbits, lastleaf ))
		return true;

	return false;
}

/*
=============
pfnCheckVisibility

=============
*/
static int GAME_EXPORT pfnCheckVisibility( const edict_t *ent, byte *pset )
{
	int	i;
	qboolean large_leafs = FBitSet( sv.worldmodel->flags, MODEL_QBSP2 );

	if( !SV_IsValidEdict( ent ))
		return 0;

	// vis not set - fullvis enabled
	if( !pset ) return 1;

	if( FBitSet( ent->v.flags, FL_CUSTOMENTITY ) && ent->v.owner && FBitSet( ent->v.owner->v.flags, FL_CLIENT ))
		ent = ent->v.owner;	// upcast beams to my owner

	if( ent->headnode < 0 )
	{
		// check individual leafs
		for( i = 0; i < ent->num_leafs; i++ )
		{
			if( large_leafs )
			{
				if( CHECKVISBIT( pset, ent->leafnums32[i] ))
					return 1;	// visible passed by leaf
			}
			else
			{
				if( CHECKVISBIT( pset, ent->leafnums16[i] ))
					return 1;	// visible passed by leaf
			}
		}

		return 0;
	}
	else
	{
		int leafnum;

		for( i = 0; i < MAX_ENT_LEAFS( large_leafs ); i++ )
		{
			if( large_leafs )
				leafnum = ent->leafnums32[i];
			else
				leafnum = ent->leafnums16[i];
			if( leafnum == -1 ) break;

			if( CHECKVISBIT( pset, leafnum ))
				return 1;	// visible passed by leaf
		}

		// too many leafs for individual check, go by headnode
		if( !Mod_HeadnodeVisible( sv.worldmodel, &sv.worldmodel->nodes[ent->headnode], pset, &leafnum ))
			return 0;

		if( large_leafs )
			((edict_t *)ent)->leafnums32[ent->num_leafs] = leafnum;
		else
			((edict_t *)ent)->leafnums16[ent->num_leafs] = leafnum;

		((edict_t *)ent)->num_leafs = (ent->num_leafs + 1) % MAX_ENT_LEAFS( large_leafs );

		return 2;	// visible passed by headnode
	}
}

/*
=============
pfnCanSkipPlayer

=============
*/
static int GAME_EXPORT pfnCanSkipPlayer( const edict_t *player )
{
	sv_client_t	*cl;

	if(( cl = SV_ClientFromEdict( player, false )) == NULL )
		return false;

	return FBitSet( cl->flags, FCL_LOCAL_WEAPONS ) ? true : false;
}

/*
=============
pfnSetGroupMask

=============
*/
static void GAME_EXPORT pfnSetGroupMask( int mask, int op )
{
	svs.groupmask = mask;
	svs.groupop = op;
}

/*
=============
pfnCreateInstancedBaseline

=============
*/
static int GAME_EXPORT pfnCreateInstancedBaseline( int classname, struct entity_state_s *baseline )
{
	if( !baseline || sv.num_instanced >= MAX_CUSTOM_BASELINES )
		return 0;

	// g-cont. must sure that classname is really allocated
	sv.instanced[sv.num_instanced].classname = SV_CopyString( SV_GetString( classname ));
	sv.instanced[sv.num_instanced].baseline = *baseline;
	sv.num_instanced++;

	return sv.num_instanced;
}

/*
=============
pfnEndSection

=============
*/
static void GAME_EXPORT pfnEndSection( const char *pszSection )
{
	if( !Q_stricmp( "oem_end_credits", pszSection ))
		Host_Credits ();
	else Cbuf_AddText( "\ndisconnect\n" );
}

/*
=============
pfnGetPlayerUserId

=============
*/
static int GAME_EXPORT pfnGetPlayerUserId( edict_t *e )
{
	sv_client_t	*cl;

	if(( cl = SV_ClientFromEdict( e, false )) == NULL )
		return -1;
	return cl->userid;
}

/*
=============
pfnGetPlayerStats

=============
*/
static void GAME_EXPORT pfnGetPlayerStats( const edict_t *pClient, int *ping, int *packet_loss )
{
	sv_client_t	*cl;

	if( packet_loss ) *packet_loss = 0;
	if( ping ) *ping = 0;

	if(( cl = SV_ClientFromEdict( pClient, false )) == NULL )
		return;

	if( packet_loss ) *packet_loss = cl->packet_loss;
	if( ping ) *ping = cl->latency * 1000;
}

static void GAME_EXPORT Cmd_AddServerCommand( const char *cmd_name, xcommand_t function )
{
	Cmd_AddCommandEx( cmd_name, function, "server command", CMD_SERVERDLL, __func__ );
}

/*
=============
pfnForceUnmodified

=============
*/
static void GAME_EXPORT pfnForceUnmodified( FORCE_TYPE type, float *mins, float *maxs, const char *filename )
{
	if( COM_StringEmptyOrNULL( filename ))
		return;

	if( sv.state == ss_loading )
	{
		for( int i = 0; i < MAX_MODELS; i++ )
		{
			consistency_t *pc = &sv.consistency_list[i];

			if( !pc->filename )
			{
				if( mins ) VectorCopy( mins, pc->mins );
				if( maxs ) VectorCopy( maxs, pc->maxs );
				pc->filename = SV_CopyString( filename );
				pc->check_type = type;
				return;
			}
			else if( !Q_strcmp( filename, pc->filename ))
				return;
		}
		Host_Error( "MAX_MODELS limit exceeded (%d)\n", MAX_MODELS );
	}
	else
	{
		for( int i = 0; i < MAX_MODELS; i++ )
		{
			consistency_t *pc = &sv.consistency_list[i];
			if( !pc->filename ) continue;

			if( !Q_strcmp( filename, pc->filename ))
				return;
		}
		Con_Printf( S_ERROR "Failed to enforce consistency for %s: was not precached\n", filename );
	}
}

/*
=============
pfnVoice_GetClientListening

=============
*/
static qboolean GAME_EXPORT pfnVoice_GetClientListening( int iReceiver, int iSender )
{
	iReceiver -= 1;
	iSender -= 1;

	if( iReceiver < 0 || iReceiver >= svs.maxclients || iSender < 0 || iSender >= svs.maxclients )
		return false;

	return (FBitSet( svs.clients[iSender].listeners, BIT( iReceiver )) != 0 );
}

/*
=============
pfnVoice_SetClientListening

=============
*/
static qboolean GAME_EXPORT pfnVoice_SetClientListening( int iReceiver, int iSender, qboolean bListen )
{
	iReceiver -= 1;
	iSender -= 1;

	if( iReceiver < 0 || iReceiver >= svs.maxclients || iSender < 0 || iSender >= svs.maxclients )
		return false;

	if( bListen ) SetBits( svs.clients[iSender].listeners, BIT( iReceiver ));
	else ClearBits( svs.clients[iSender].listeners, BIT( iReceiver ));

	return true;
}

/*
=============
pfnGetPlayerAuthId

These function must returns cd-key hashed value
but Xash3D currently doesn't have any security checks
return nullstring for now
=============
*/
static const char *GAME_EXPORT pfnGetPlayerAuthId( edict_t *e )
{
	return SV_GetClientIDString( SV_ClientFromEdict( e, false ));
}

/*
=============
pfnQueryClientCvarValue

request client cvar value
=============
*/
static void GAME_EXPORT pfnQueryClientCvarValue( const edict_t *player, const char *cvarName )
{
	sv_client_t *cl;

	if( COM_StringEmptyOrNULL( cvarName ))
		return;

	if(( cl = SV_ClientFromEdict( player, false )) != NULL )
	{
		MSG_BeginServerCmd( &cl->netchan.message, svc_querycvarvalue );
		MSG_WriteString( &cl->netchan.message, cvarName );
	}
	else
	{
		if( svgame.dllFuncs2.pfnCvarValue )
			svgame.dllFuncs2.pfnCvarValue( player, "Bad Player" );
		Con_Printf( S_ERROR "%s: tried to send to a non-client!\n", __func__ );
	}
}

/*
=============
pfnQueryClientCvarValue2

request client cvar value (bugfixed)
=============
*/
static void GAME_EXPORT pfnQueryClientCvarValue2( const edict_t *player, const char *cvarName, int requestID )
{
	sv_client_t *cl;

	if( COM_StringEmptyOrNULL( cvarName ))
		return;

	if(( cl = SV_ClientFromEdict( player, false )) != NULL )
	{
		MSG_BeginServerCmd( &cl->netchan.message, svc_querycvarvalue2 );
		MSG_WriteLong( &cl->netchan.message, requestID );
		MSG_WriteString( &cl->netchan.message, cvarName );
	}
	else
	{
		if( svgame.dllFuncs2.pfnCvarValue2 )
			svgame.dllFuncs2.pfnCvarValue2( player, requestID, cvarName, "Bad Player" );
		Con_Printf( S_ERROR "%s: tried to send to a non-client!\n", __func__ );
	}
}

/*
=============
pfnEngineStub

extended iface stubs
=============
*/
static int GAME_EXPORT pfnGetLocalizedStringLength( const char *label )
{
	return 0;
}


/*
=============
pfnRegisterTutorMessageShown

only exists in PlayStation version
=============
*/
static void GAME_EXPORT pfnRegisterTutorMessageShown( int mid )
{
}

/*
=============
pfnGetTimesTutorMessageShown

only exists in PlayStation version
=============
*/
static int GAME_EXPORT pfnGetTimesTutorMessageShown( int mid )
{
	return 0;
}

static void GAME_EXPORT pfnGetGameDir( char *out )
{
	char rootdir[MAX_SYSPATH];

	if( !out )
		return;

	if( !FBitSet( host.bugcomp, BUGCOMP_GET_GAME_DIR_FULL_PATH ))
	{
		Q_strncpy( out, GI->gamefolder, 256 );
	}
	else
	{
		// in GoldSrc pre-1.1.1.1, it's a full path to game directory, limited by 256 characters
		// however the full path might easily overflow that limitation
		// here we check if it would overflow and just return game folder in that case
		if( !g_fsapi.GetRootDirectory( rootdir, sizeof( rootdir ))
			|| Q_snprintf( out, 256, "%s/%s", rootdir, GI->gamefolder ) < 0 )
		{
			Q_strncpy( out, GI->gamefolder, 256 );
		}
	}
}

static cvar_t* GAME_EXPORT SV_CvarGetPointer( const char *szVarName )
{
	cvar_t *result = (cvar_t *)Cvar_FindVar( szVarName );

	if( !result )
		Con_DPrintf( S_WARN "%s: server tried to get non-existent cvar \"%s\"\n", __func__, szVarName );
	
	return result;
}

// engine callbacks
static enginefuncs_t gEngfuncs =
{
	pfnPrecacheModel,
	SV_SoundIndex,
	SV_SetModel,
	pfnModelIndex,
	pfnModelFrames,
	pfnSetSize,
	pfnChangeLevel,
	pfnGetSpawnParms,
	pfnSaveSpawnParms,
	pfnVecToYaw,
	VectorAngles,
	pfnMoveToOrigin,
	pfnChangeYaw,
	pfnChangePitch,
	SV_FindEntityByString,
	SV_LightForEntity,
	pfnFindEntityInSphere,
	pfnFindClientInPVS,
	pfnEntitiesInPVS,
	pfnMakeVectors,
	AngleVectors,
	SV_AllocEdict,
	pfnRemoveEntity,
	pfnCreateNamedEntity,
	pfnMakeStatic,
	pfnEntIsOnFloor,
	pfnDropToFloor,
	pfnWalkMove,
	pfnSetOrigin,
	SV_StartSound,
	pfnEmitAmbientSound,
	pfnTraceLine,
	pfnTraceToss,
	pfnTraceMonsterHull,
	pfnTraceHull,
	pfnTraceModel,
	pfnTraceTexture,
	pfnTraceSphere,
	pfnGetAimVector,
	pfnServerCommand,
	pfnServerExecute,
	pfnClientCommand,
	pfnParticleEffect,
	pfnLightStyle,
	pfnDecalIndex,
	SV_PointContents,
	pfnMessageBegin,
	pfnMessageEnd,
	pfnWriteByte,
	pfnWriteChar,
	pfnWriteShort,
	pfnWriteLong,
	pfnWriteAngle,
	pfnWriteCoord,
	pfnWriteString,
	pfnWriteEntity,
	pfnCvar_RegisterServerVariable,
	Cvar_VariableValue,
	Cvar_VariableString,
	Cvar_SetValue,
	Cvar_Set,
	pfnAlertMessage,
	pfnEngineFprintf,
	pfnPvAllocEntPrivateData,
	pfnPvEntPrivateData,
	SV_FreePrivateData,
	SV_GetString,
	SV_AllocString,
	pfnGetVarsOfEnt,
	pfnPEntityOfEntOffset,
	pfnEntOffsetOfPEntity,
	pfnIndexOfEdict,
	pfnPEntityOfEntIndexBroken,
	pfnFindEntityByVars,
	pfnGetModelPtr,
	pfnRegUserMsg,
	pfnAnimationAutomove,
	pfnGetBonePosition,
	pfnFunctionFromName,
	pfnNameForFunction,
	pfnClientPrintf,
	pfnServerPrint,
	Cmd_Args,
	Cmd_Argv,
	(void*)Cmd_Argc,
	pfnGetAttachment,
	CRC32_Init,
	CRC32_ProcessBuffer,
	CRC32_ProcessByte,
	CRC32_Final,
	COM_RandomLong,
	COM_RandomFloat,
	pfnSetView,
	Sys_FloatTime,
	pfnCrosshairAngle,
	COM_LoadFileForMe,
	COM_FreeFile,
	pfnEndSection,
	pfnCompareFileTime,
	pfnGetGameDir,
	pfnCvar_RegisterEngineVariable,
	pfnFadeClientVolume,
	pfnSetClientMaxspeed,
	SV_FakeConnect,
	pfnRunPlayerMove,
	pfnNumberOfEntities,
	pfnGetInfoKeyBuffer,
	Info_ValueForKey,
	pfnSetValueForKey,
	pfnSetClientKeyValue,
	pfnIsMapValid,
	pfnStaticDecal,
	SV_GenericIndex,
	pfnGetPlayerUserId,
	pfnBuildSoundMsg,
	pfnIsDedicatedServer,
	SV_CvarGetPointer,
	pfnGetPlayerWONId,
	(void*)Info_RemoveKey,
	pfnGetPhysicsKeyValue,
	pfnSetPhysicsKeyValue,
	pfnGetPhysicsInfoString,
	pfnPrecacheEvent,
	SV_PlaybackEventFull,
	pfnSetFatPVS,
	pfnSetFatPAS,
	pfnCheckVisibility,
	Delta_SetField,
	Delta_UnsetField,
	Delta_AddEncoder,
	pfnGetCurrentPlayer,
	pfnCanSkipPlayer,
	Delta_FindField,
	Delta_SetFieldByIndex,
	Delta_UnsetFieldByIndex,
	pfnSetGroupMask,
	pfnCreateInstancedBaseline,
	(void*)Cvar_DirectSet,
	pfnForceUnmodified,
	pfnGetPlayerStats,
	Cmd_AddServerCommand,
	pfnVoice_GetClientListening,
	pfnVoice_SetClientListening,
	pfnGetPlayerAuthId,
	pfnSequenceGet,
	pfnSequencePickSentence,
	COM_FileSize,
	Sound_GetApproxWavePlayLen,
	pfnIsCareerMatch,
	pfnGetLocalizedStringLength,
	pfnRegisterTutorMessageShown,
	pfnGetTimesTutorMessageShown,
	pfnProcessTutorMessageDecayBuffer,
	pfnConstructTutorMessageDecayBuffer,
	pfnResetTutorMessageDecayData,
	pfnQueryClientCvarValue,
	pfnQueryClientCvarValue2,
	COM_CheckParm,
	pfnPEntityOfEntIndexAllEntities,
};

static void SV_FreeKeyValueString( const char *value )
{
#if XASH_GAMECUBE
	if( SV_GCKeyValueIsSlab( value ))
		return;
#endif
	Mem_Free( (void *)value );
}

static void SV_FreeKeyValueStrings( KeyValueData *kvd, int numpairs )
{
	for( int i = 0; i < numpairs; i++ )
	{
		SV_FreeKeyValueString( kvd[i].szKeyName );
		SV_FreeKeyValueString( kvd[i].szValue );
	}
}

#if XASH_GAMECUBE
static qboolean SV_GCMapSmokeRoute( void )
{
	return GC_MapLoadMemoryOpt();
}

/* Per-entity spawn breadcrumbs. Fullphysics denser maps (c5a1 ~600 ents)
 * emit ~1300 OSReports and drop MAP_READY / entity lump spawn ready from the
 * EXI FIFO (probe 20261105-100000). Keep sparse progress only. */
static qboolean SV_GCMapEntityDiagVerbose( void )
{
	if( Sys_CheckParm( "-gcfullphysics" ))
		return false;
	return SV_GCMapSmokeRoute();
}

/* CapFaces progressive spawn: decorative ents are optional when Flipper draws
 * from cf_*.gcp. Soft-skip them so dense maps fit the 460 tip edict BSS. */
/* Point entities a match cannot start without: team spawn points and the
 * capture points. When the heap tip runs out during entity load they are still
 * spawned (each needs only its private slab slot); everything else is skipped. */
/* Half-Life brush, logic, and cinematic markers. Parse already put their
 * private block in the entity slab. Spawn only writes fields, sound names,
 * and *submodel links. scripted_sequence and scripted_sentence set solid and
 * a think one second out; they do not precache a studio model. Studio models,
 * sprites, and monsters stay skipped: those loads hang once the heap is under
 * a few kilobytes. Other GameCube titles keep their own starve lists. */
static const char *const gc_hl_slab_spawn_classes[] =
{
	"path_track",
	"path_corner",
	"ambient_generic",
	"light",
	"light_spot",
	"light_environment",
	"func_wall",
	"func_wall_toggle",
	"func_illusionary",
	"func_door",
	"func_door_rotating",
	"func_water",
	"func_train",
	"func_tracktrain",
	"multi_manager",
	"info_node",
	"info_landmark",
	"info_target",
	"trigger_changelevel",
	"trigger_auto",
	"trigger_once",
	"trigger_autosave",
	"trigger_hurt",
	"trigger_multiple",
	"trigger_relay",
	"scripted_sequence",
	"scripted_sentence",
};
static int gc_tip_kept;
static int gc_tip_skipped;

static qboolean SV_GCHlSlabSpawnClass( const char *classname )
{
	size_t i;

	/* Map name is not the title: a Lost Coast or Medal of Honor boot can
	 * load a map that does not start with dod_. Only the Half-Life DOL
	 * (gamefolder valve) uses this table. */
	if( !classname || !classname[0] || !GI || !GI->gamefolder[0]
		|| Q_stricmp( GI->gamefolder, "valve" ))
		return false;
	for( i = 0; i < sizeof( gc_hl_slab_spawn_classes ) / sizeof( gc_hl_slab_spawn_classes[0] ); i++ )
	{
		if( !Q_strcmp( classname, gc_hl_slab_spawn_classes[i] ))
			return true;
	}
	return false;
}

static qboolean SV_GCEntityKeptWhenStarved( const char *classname )
{
	return classname
		&& ( !Q_strncmp( classname, "info_player_", 12 )
			|| !Q_strcmp( classname, "dod_control_point" )
			|| SV_GCHlSlabSpawnClass( classname ));
}

static void SV_GCReportTipSpawn( void )
{
	int counts[sizeof( gc_hl_slab_spawn_classes ) / sizeof( gc_hl_slab_spawn_classes[0] )];
	int live = 0;
	int e, i;

	memset( counts, 0, sizeof( counts ));
	for( e = 0; e < svgame.numEntities; e++ )
	{
		edict_t *ed = SV_EdictNum( e );
		const char *cn;

		if( !ed || ed->free )
			continue;
		live++;
		cn = SV_ClassName( ed );
		if( !cn )
			continue;
		for( i = 0; i < (int)( sizeof( counts ) / sizeof( counts[0] )); i++ )
		{
			if( !Q_strcmp( cn, gc_hl_slab_spawn_classes[i] ))
			{
				counts[i]++;
				break;
			}
		}
	}
	Con_Reportf( "Xash3D GameCube: tip-starved kept=%d skipped=%d live=%d\n",
		gc_tip_kept, gc_tip_skipped, live );
	/* One short line per class. A single packed line was cut by the
	 * OSReport cap and the tail glued onto the next message. */
	for( i = 0; i < (int)( sizeof( counts ) / sizeof( counts[0] )); i++ )
	{
		if( !counts[i] )
			continue;
		Con_Reportf( "Xash3D GameCube: live class %s=%d\n",
			gc_hl_slab_spawn_classes[i], counts[i] );
	}
}

/* Entities retail DoD maps need for parity: brush walls players collide with
 * or see, and the map logic their target chains run through. They spawn on
 * the DoD route unless the entity slab or edict table is nearly spent; then they
 * fall back to the old soft-skip so the map still loads. */
static qboolean SV_GCParityEntity( const char *classname )
{
	return !Q_strcmp( classname, "func_wall" )
		|| !Q_strcmp( classname, "func_illusionary" )
		|| !Q_strcmp( classname, "func_wall_toggle" )
		|| !Q_strcmp( classname, "info_target" )
		|| !Q_strcmp( classname, "trigger_relay" )
		|| !Q_strcmp( classname, "trigger_auto" )
		|| !Q_strcmp( classname, "trigger_changetarget" )
		/* Map sound and scripted effects, kept within the edict budget:
		 * the round-win fanfares (ambience/uswin.wav, germanwin.wav,
		 * britwin.wav) are ambient_generics fired by the win relays, and
		 * map ambience, scripted blasts and smoke come from these too. */
		|| !Q_strcmp( classname, "ambient_generic" )
		|| !Q_strcmp( classname, "env_explosion" )
		|| !Q_strcmp( classname, "env_shooter" )
		|| !Q_strcmp( classname, "env_sprite" )
		|| !Q_strcmp( classname, "env_shake" );
}

/* Their private data comes from the static entity slab, not the heap (on
 * dod_charlie the heap is already under 48 KiB during the entity loop, which
 * skipped every func_wall). So the guard is the slab and the edict table,
 * plus a true heap floor for the strings and links each one adds. */
/* How many parity entities this map can keep: what the edict table holds
 * after the entities that always spawn (SV_GCBudgetParityEntities), so the
 * ones late in the lump (doors, capture areas, round logic) still fit. */
static int gc_parity_budget = 0x7fffffff;
static int gc_parity_kept;
/* Parity tiers, kept in this order when the budget is short: 0 brush walls
 * players collide with, 1 map logic (target chains, ambient_generic sounds,
 * env_explosion), 2 switchable lights and decorative effects. */
#define GC_PARITY_TIERS 3
static int gc_parity_tier_budget[GC_PARITY_TIERS] = { 0x7fffffff, 0x7fffffff, 0x7fffffff };
static int gc_parity_tier_kept[GC_PARITY_TIERS];
static int gc_parity_tier_count[GC_PARITY_TIERS];	/* the census's per-tier totals, for the static wall credit */
/* Slots left free for run-time entities (weapons, grenades, weapon boxes,
 * temp ents). DoD builds have five client slots; four bots and a player
 * add 16-18 entities on dod_charlie, so 32 keeps twice that. */
#define GC_PARITY_RUNTIME_RESERVE 32
/* Per player: a DoD loadout is three or four weapon entities plus grenades in
 * flight; the fixed 32 was sized for five slots and ran out at 12 bots (kalt,
 * 8 bots, reached 445 of 460 edicts). Eight more cover weapon boxes
 * (DOD_MAX_BOXES 6) and temp ents. */
#define GC_PARITY_RUNTIME_PER_CLIENT 4
static int SV_GCParityRuntimeReserve( void )
{
	const int scaled = GC_PARITY_RUNTIME_PER_CLIENT * svs.maxclients + 8;

	return scaled > GC_PARITY_RUNTIME_RESERVE ? scaled : GC_PARITY_RUNTIME_RESERVE;
}

/* The edicts a map's own entities may fill. A capture build's bigger table
 * (XASH_GC_MAX_EDICTS) is for the scripted cast: with the map allowed into
 * it, dod_charlie's optional entities took ~100 of the extra slots and a
 * 48-actor cast still came up 24 short. */
#ifndef GC_MAP_EDICT_CAP
#define GC_MAP_EDICT_CAP 460
#endif
static int SV_GCMapEdictCap( void )
{
	return GI->max_edicts < GC_MAP_EDICT_CAP ? GI->max_edicts : GC_MAP_EDICT_CAP;
}

/* The heap a parity entity needs to spawn. Solid walls (tier 0) and pure logic entities (relays, retargeters, auto
 * triggers, info_target: an edict and a 112-byte slab entry, no model/sound/sprite load) cost almost no heap, so they
 * only give way at 4 KB; everything else keeps the 16 KB guard. Charlie's entities spawn with 13-16 KB free: at a flat
 * 16 KB its whole objective logic (relays/changetargets) was dropped from run to run. */
static unsigned SV_GCParityHeapFloorKB( const char *classname, int tier )
{
	if( tier == 0 || !Q_strcmp( classname, "trigger_relay" ) || !Q_strcmp( classname, "trigger_changetarget" )
		|| !Q_strcmp( classname, "trigger_auto" ) || !Q_strcmp( classname, "info_target" ))
		return 4;
	return 16;
}

static int SV_GCParityTier( const char *classname )
{
	if( !Q_strcmp( classname, "func_wall" ) || !Q_strcmp( classname, "func_wall_toggle" )
		|| !Q_strcmp( classname, "func_illusionary" ))
		return 0;
	if( !Q_strcmp( classname, "light" ) || !Q_strcmp( classname, "light_spot" )
		|| !Q_strcmp( classname, "env_shooter" ) || !Q_strcmp( classname, "env_sprite" )
		|| !Q_strcmp( classname, "env_shake" ))
		return 2;
	return 1;
}

/* Which condition tripped, for the per-class tally (heap, slab, edicts, budget). */
static int gc_parity_why[4];

static qboolean SV_GCEntityPressure( unsigned floor_kb )
{
	/* Tier 0 (func_wall family) is solid geometry players walk into and shoot at: it costs an edict and a 112-byte slab
	 * entry, almost no heap, so it only gives way at 4 KB. The rest keeps the 16 KB guard. (Charlie sat at 13-16 KB
	 * when the entities spawned: whether ALL its parity entities, walls included, were dropped depended on noise.) */
	const qboolean heap = GC_MemHeapFreeBytes() < floor_kb * 1024u;
	const qboolean slab = gc_ent_priv_slab_used >= sizeof( gc_ent_priv_slab ) / 8u * 7u;
	const qboolean ents = svgame.numEntities >= SV_GCMapEdictCap() - SV_GCParityRuntimeReserve();

	if( heap )
		gc_parity_why[0]++;
	else if( slab )
		gc_parity_why[1]++;
	else if( ents )
		gc_parity_why[2]++;
	return heap || slab || ents;
}

/* An unnamed func_illusionary is non-solid decoration nothing can target:
 * the CapFaces world bake already draws its faces, so an edict for it would
 * only cost a networked entity per frame (dod_charlie has 95). */
static qboolean SV_GCBakedIllusionary( const char *classname, qboolean named )
{
	return !named && !Q_strcmp( classname, "func_illusionary" );
}

/* GoldSrc's CLight removes itself unless it has a targetname; a named light
 * is a switchable light style and counts as a parity entity. */
static qboolean SV_GCParityLight( const edict_t *ent, const char *classname )
{
	return ( !Q_strcmp( classname, "light" ) || !Q_strcmp( classname, "light_spot" ))
		&& ent && ent->v.targetname;
}

/* Per-class tally of the parity gate (kept / skipped), printed once at the "entity spawn" stage. */
static struct { char name[32]; int kept, skipped; } gc_parity_tally[32];

static void SV_GCParityTally( const char *classname, qboolean skip )
{
	int i;

	for( i = 0; i < ARRAYSIZE( gc_parity_tally ) && gc_parity_tally[i].name[0]; i++ )
		if( !Q_strcmp( gc_parity_tally[i].name, classname ))
			break;
	if( i >= ARRAYSIZE( gc_parity_tally ))
		return;
	if( !gc_parity_tally[i].name[0] )
		Q_strncpy( gc_parity_tally[i].name, classname, sizeof( gc_parity_tally[i].name ));
	if( skip )
		gc_parity_tally[i].skipped++;
	else
		gc_parity_tally[i].kept++;
}

void SV_GCParityReport( void )
{
	char line[512];
	int i, n = 0;

	for( i = 0; i < ARRAYSIZE( gc_parity_tally ) && gc_parity_tally[i].name[0]; i++ )
		n += Q_snprintf( line + n, sizeof( line ) - n, " %s=%d/%d", gc_parity_tally[i].name,
			gc_parity_tally[i].kept, gc_parity_tally[i].skipped );
	if( n > 0 )
		Con_Reportf( "Xash3D GameCube: DoD parity tally (kept/skipped):%s | pressure: heap<16KB %d, private slab %d, edicts %d; budget/tier skips are the rest\n", line,
			gc_parity_why[0], gc_parity_why[1], gc_parity_why[2] );
	memset( gc_parity_why, 0, sizeof( gc_parity_why ));
	memset( gc_parity_tally, 0, sizeof( gc_parity_tally ));
}

/* gc_static_walls: 0 off, 3 records without edict and without the draw path (diagnostic), 1 unnamed plain func_walls become static records with no edict (collision only until the
 * client side draws them), 2 records AND edicts (the self test compares them at spawn complete). */
int SV_GCStaticWallsMode( void )
{
	/* Not Cvar_Get: that would replace the FCVAR_TEMPORARY cvar the disc cfg ("cvar gc_static_walls 2") created with a
	 * fresh default. The console (server.cfg / autoexec) can still create it. */
	convar_t *cv = Cvar_FindVar( "gc_static_walls" );

	return cv ? (int)cv->value : 0;
}

static qboolean SV_GCStaticWallRecord( edict_t *ent )
{
	const char *name = SV_GetString( ent->v.model );
	model_t *mod;
	int mi;

	if( !name || name[0] != '*' || ent->v.targetname || ent->v.rendermode != kRenderNormal || ent->v.renderfx != kRenderFxNone
		|| !VectorIsNull( ent->v.angles ))
		return false;
	if(( mi = SV_ModelIndex( name )) <= 0 || mi >= MAX_MODELS )
		return false;
	mod = sv.models[mi];
	if( !mod )
		mod = Mod_ForName( sv.model_precache[mi], false, false );
	if( !mod || mod->type != mod_brush )
		return false;
	if( !SV_GCStaticWallAdd( mi, ent->v.origin, mod->mins, mod->maxs ))
		return false;
	/* In mode 1 this wall never gets an edict: its tier-0 slot in the edict budget is free for the map logic (tier 1),
	 * which the census sized as if every wall were an edict. */
	if(( SV_GCStaticWallsMode() == 1 || SV_GCStaticWallsMode() == 3 ) && gc_parity_tier_budget[1] < gc_parity_tier_count[1] )
	{
		gc_parity_tier_budget[1]++;
		gc_parity_budget++;
	}
	return true;
}

/* Self test (mode 2, at spawn complete): the same trace against each record's hull and against its func_wall edict must
 * agree exactly; prints the mismatch count and the first few. */
void SV_GCStaticWallsSelfTest( void )
{
	static const float hulls[3][6] = {
		{ 0, 0, 0, 0, 0, 0 }, { -16, -16, -36, 16, 16, 36 }, { -16, -16, -18, 16, 16, 18 } };
	int i, k, tests = 0, bad = 0, noedict = 0, n = SV_GCStaticWallCount();
	byte gc_sw_noedict[256] = { 0 };

	if( SV_GCStaticWallsMode() != 2 || n <= 0 )
		return;
	for( i = 0; i < n; i++ )
	{
		vec3_t amin, amax;
		int mi, j;
		edict_t *ed = NULL;

		SV_GCStaticWallBounds( i, amin, amax, &mi );
		for( j = 1; j < svgame.numEntities; j++ )
		{
			edict_t *e = SV_EdictNum( j );

			if( !e->free && e->v.modelindex == mi && e->v.solid == SOLID_BSP && !Q_strcmp( SV_ClassName( e ), "func_wall" ))
			{
				ed = e;
				break;
			}
		}
		if( !ed )
		{
			if( i < 256 )
				gc_sw_noedict[i] = 1;
			if( noedict++ < 6 )
				Con_Reportf( "Xash3D GameCube: static wall record %d (model *%d, origin %.0f %.0f %.0f) has no edict (the parity budget skipped its func_wall)\n",
					i, mi, ( amin[0] + amax[0] ) * 0.5f, ( amin[1] + amax[1] ) * 0.5f, ( amin[2] + amax[2] ) * 0.5f );
			continue;
		}
		for( k = 0; k < 96; k++ )
		{
			vec3_t start, end, mins, maxs;
			trace_t a, b;
			const float *hl = hulls[k % 3];
			int c;

			for( c = 0; c < 3; c++ )
			{
				start[c] = COM_RandomFloat( amin[c] - 80.0f, amax[c] + 80.0f );
				end[c] = COM_RandomFloat( amin[c] - 80.0f, amax[c] + 80.0f );
				mins[c] = hl[c];
				maxs[c] = hl[3 + c];
			}
			SV_ClipMoveToEntity( ed, start, mins, maxs, end, &a );
			SV_GCStaticWallTrace( i, start, mins, maxs, end, &b );
			tests++;
			if( a.fraction != b.fraction || a.startsolid != b.startsolid || a.allsolid != b.allsolid
				|| !VectorCompare( a.plane.normal, b.plane.normal ) || !VectorCompare( a.endpos, b.endpos ))
			{
				if( bad++ < 4 )
					Con_Reportf( S_ERROR "Xash3D GameCube: static wall %d mismatch: frac %f/%f solid %d/%d normal (%.2f %.2f %.2f)/(%.2f %.2f %.2f)\n",
						i, a.fraction, b.fraction, a.startsolid, b.startsolid, a.plane.normal[0], a.plane.normal[1], a.plane.normal[2],
						b.plane.normal[0], b.plane.normal[1], b.plane.normal[2] );
			}
		}
	}
	{
		/* Whole-path check: SV_Move with the records on (records + the edicts) against the edicts alone must agree on
		 * everything except which edict a wall hit reports (the world for a record). */
		extern qboolean gc_static_walls_disable;
		int mv_tests = 0, mv_bad = 0, mv_world = 0, mv_startsolid = 0;

		/* A record without an edict is collision the edict-only trace lacks by construction: leave those out of this
		 * comparison and do not start rays around them (caen records 102/103 sit next to record 6; rays sampled around
		 * record 6 that hit record 103 were reported as record 6 mismatches). */
		for( i = 0; i < n && i < 256; i++ )
			if( gc_sw_noedict[i] )
				SV_GCStaticWallSetSkip( i, true );

		for( i = 0; i < n; i++ )
		{
			vec3_t amin, amax;
			int mi, hk;

			if( i < 256 && gc_sw_noedict[i] )
				continue;
			SV_GCStaticWallBounds( i, amin, amax, &mi );
			for( k = 0; k < 120; k++ )
			{
				vec3_t start, end, mins, maxs;
				trace_t a, b;
				const float *hl = hulls[k % 3];
				int c;

				for( c = 0; c < 3; c++ )
				{
					start[c] = COM_RandomFloat( amin[c] - 80.0f, amax[c] + 80.0f );
					end[c] = COM_RandomFloat( amin[c] - 80.0f, amax[c] + 80.0f );
					mins[c] = hl[c];
					maxs[c] = hl[3 + c];
				}
				gc_static_walls_disable = false;
				a = SV_Move( start, mins, maxs, end, ( k & 1 ) ? MOVE_NOMONSTERS : MOVE_NORMAL, NULL, false );
				gc_static_walls_disable = true;
				b = SV_Move( start, mins, maxs, end, ( k & 1 ) ? MOVE_NOMONSTERS : MOVE_NORMAL, NULL, false );
				gc_static_walls_disable = false;
				mv_tests++;
				if( a.ent == SV_EdictNum( 0 ) && b.ent != SV_EdictNum( 0 ))
					mv_world++;
				if( a.fraction != b.fraction || a.startsolid != b.startsolid || a.allsolid != b.allsolid
					|| !VectorCompare( a.plane.normal, b.plane.normal ) || !VectorCompare( a.endpos, b.endpos ))
				{
					/* A trace that STARTS inside a solid is order dependent in World_CombineTraces (a startsolid trace
					 * replaces whatever was combined before it), and the records run after the area-node walk: report
					 * those separately from real disagreements. */
					if( a.startsolid || b.startsolid || a.allsolid || b.allsolid )
						mv_startsolid++;
					else if( mv_bad++ < 6 )
					{
						edict_t *we = NULL;
						int j2;

						Con_Reportf( S_ERROR "Xash3D GameCube: static wall SV_Move mismatch rec %d: frac %f/%f ent %d/%d\n",
							i, a.fraction, b.fraction, a.ent ? NUM_FOR_EDICT( a.ent ) : -1, b.ent ? NUM_FOR_EDICT( b.ent ) : -1 );
						for( j2 = 1; j2 < svgame.numEntities && !we; j2++ )
						{
							edict_t *e2 = SV_EdictNum( j2 );

							if( !e2->free && e2->v.modelindex == mi && !Q_strcmp( SV_ClassName( e2 ), "func_wall" ))
								we = e2;
						}
						if( we && mv_bad <= 3 )
						{
							/* The same ray against the edict and against the record, no path filters: a difference here is in the
							 * clip fields, none means SV_ClipToEntity or the area walk drops the edict. */
							trace_t te, tr;

							SV_ClipMoveToEntity( we, start, mins, maxs, end, &te );
							SV_GCStaticWallTrace( i, start, mins, maxs, end, &tr );
							Con_Reportf( "Xash3D GameCube:   same ray: edict clip frac %f startsolid %d, record clip frac %f startsolid %d; edict angles %.1f %.1f %.1f size %.0f %.0f %.0f rendermode %d skin %d effects %x group %d groupinfo %x owner %d\n",
								te.fraction, te.startsolid, tr.fraction, tr.startsolid, we->v.angles[0], we->v.angles[1], we->v.angles[2],
								we->v.size[0], we->v.size[1], we->v.size[2], we->v.rendermode, we->v.skin, we->v.effects, we->v.groupinfo, we->v.groupinfo,
								we->v.owner ? NUM_FOR_EDICT( we->v.owner ) : 0 );
						}
						if( we && mv_bad <= 2 )
							Con_Reportf( "Xash3D GameCube:   rec %d model *%d edict %d solid %d movetype %d flags %x absmin %.0f %.0f %.0f absmax %.0f %.0f %.0f linked %d origin %.0f %.0f %.0f\n",
								i, mi, NUM_FOR_EDICT( we ), we->v.solid, we->v.movetype, we->v.flags, we->v.absmin[0], we->v.absmin[1], we->v.absmin[2],
								we->v.absmax[0], we->v.absmax[1], we->v.absmax[2], we->area.prev != NULL, we->v.origin[0], we->v.origin[1], we->v.origin[2] );
						else if( !we && mv_bad <= 2 )
							Con_Reportf( "Xash3D GameCube:   rec %d model *%d: no plain func_wall edict carries this model index\n", i, mi );
					}
				}
			}
		}
		for( i = 0; i < n && i < 256; i++ )
			SV_GCStaticWallSetSkip( i, false );
		Con_Reportf( "Xash3D GameCube: static wall SV_Move test: %d traces, %d mismatches (+%d start-solid order cases), %d hits reported as the world edict\n",
			mv_tests, mv_bad, mv_startsolid, mv_world );
	}
	Con_Reportf( "Xash3D GameCube: static wall self test: %d records, %d traces, %d mismatches, %d records without an edict\n",
		n, tests, bad, noedict );
}

static qboolean SV_GCCapFacesOptionalEntity( const edict_t *ent, const char *classname )
{
	if( COM_StringEmpty( classname ))
		return false;
	if( ent && SV_GCBakedIllusionary( classname, ent->v.targetname != 0 ))
		return true;
	if( ent && !Q_strcmp( classname, "func_wall" ) && SV_GCStaticWallsMode() >= 1 && SV_GCStaticWallRecord( (edict_t *)ent ))
	{
		if( SV_GCStaticWallsMode() == 1 || SV_GCStaticWallsMode() == 3 )
			return true;	/* record only: no edict, no networked entity (3: and no draw path, to see what the world bake shows) */
	}
	if( SV_GCParityEntity( classname ) || SV_GCParityLight( ent, classname ))
	{
		static int kept, skipped;
		const int tier = SV_GCParityTier( classname );
		if( !kept && !skipped )
		{
			extern void GC_HeapCensusReport( const char *stage );
			GC_HeapCensusReport( "first parity entity" );
		}
		const qboolean skip = SV_GCEntityPressure( SV_GCParityHeapFloorKB( classname, tier )) || gc_parity_kept >= gc_parity_budget
			|| gc_parity_tier_kept[tier] >= gc_parity_tier_budget[tier];

		if( !skip )
		{
			gc_parity_kept++;
			gc_parity_tier_kept[tier]++;
		}

		if( skip ) skipped++; else kept++;
		SV_GCParityTally( classname, skip );
		if(( kept + skipped ) % 16 == 1 || ( skip && skipped <= 4 ))
			Con_Reportf( "Xash3D GameCube: DoD parity entity %s %s (kept=%d skipped=%d slab=%zu heap=%s edicts=%d)\n",
				classname, skip ? "skipped" : "kept", kept, skipped, gc_ent_priv_slab_used,
				Q_memprint( GC_MemHeapFreeBytes( )), svgame.numEntities );
		return skip;
	}

	/* Tip-safe CapFaces: drop decorative ents early so players / triggers /
	 * doors keep tip slots on dense maps (caen 621>460). The func_wall
	 * family and map logic below are only reached under pressure (see
	 * SV_GCParityEntity); keeping them once tip-starved caen to a black EFB
	 * (20261110-032103), before the heap guard existed.
	 * multi_manager stays: DoD's round flow (allieswin_mm / axiswin_mm on
	 * dod_charlie) runs through it, so without it no round ever ended. */
	if( !Q_strcmp( classname, "func_wall" )
		|| !Q_strcmp( classname, "func_illusionary" )
		|| !Q_strcmp( classname, "func_wall_toggle" )
		|| !Q_strcmp( classname, "infodecal" )
		|| !Q_strcmp( classname, "env_glow" )
		|| !Q_strcmp( classname, "env_fade" )
		|| !Q_strcmp( classname, "env_message" )
		|| !Q_strcmp( classname, "env_beam" )
		|| !Q_strcmp( classname, "env_laser" )
		|| !Q_strcmp( classname, "env_bubbles" )
		|| !Q_strcmp( classname, "light" )
		|| !Q_strcmp( classname, "light_spot" )
		/* light_environment stays: its Spawn sets sv_skyvec (KeyValue
		 * alone set only the sky colour), and studio models take their
		 * outdoor light direction from it, as in GoldSrc. */
		|| !Q_strcmp( classname, "info_null" )
		|| !Q_strcmp( classname, "info_target" )
		|| !Q_strcmp( classname, "info_landmark" )
		|| !Q_strcmp( classname, "trigger_auto" )
		|| !Q_strcmp( classname, "trigger_relay" )
		|| !Q_strcmp( classname, "trigger_changetarget" )
		|| !Q_strnicmp( classname, "cycler", 6 ))
		return true;
	return false;
}

/* Per-class entity census for the edict budget log (top classes first). */
#define GC_CENSUS_MAX 64
typedef struct { char name[32]; int count; } gc_census_t;

static void SV_GCCensusAdd( gc_census_t *c, int *n, const char *classname )
{
	int i;

	for( i = 0; i < *n; i++ )
	{
		if( !Q_strncmp( c[i].name, classname, sizeof( c[i].name ) - 1 ))
		{
			c[i].count++;
			return;
		}
	}
	if( *n >= GC_CENSUS_MAX )
		return;
	Q_strncpy( c[*n].name, classname, sizeof( c[*n].name ));
	c[*n].count = 1;
	( *n )++;
}

static void SV_GCCensusReport( const char *mapname, const char *what, gc_census_t *c, int n )
{
	char line[256];
	int i, j, len = 0;

	/* Insertion sort, most entities first. */
	for( i = 1; i < n; i++ )
	{
		gc_census_t t = c[i];

		for( j = i; j > 0 && c[j - 1].count < t.count; j-- )
			c[j] = c[j - 1];
		c[j] = t;
	}
	line[0] = '\0';
	for( i = 0; i < n; i++ )
	{
		len += Q_snprintf( line + len, sizeof( line ) - len, " %s=%d", c[i].name, c[i].count );
		if( len > 180 || i == n - 1 )
		{
			Con_Reportf( "Xash3D GameCube: %s census %s:%s\n", mapname, what, line );
			line[0] = '\0';
			len = 0;
		}
	}
}

/*
 * Static props: retail DoD maps place most of their decoration as env_model /
 * dod_object (dod_charlie: 177 of 904 entities). An unnamed one can never be
 * targeted, so nothing in the map can change it; it is only a model at a
 * place. Those skip the edict table (they used 150+ of charlie's 460 slots,
 * leaving none for its walls and map logic) and go into this compact list,
 * which the lean emit draws like the props it draws from edicts.
 */
gc_static_prop_t gc_static_props[GC_STATIC_PROPS_MAX];
int gc_num_static_props;
static char gc_static_prop_models[GC_STATIC_PROP_MODELS][64];
static int gc_static_prop_nmodels, gc_static_prop_deferred;

static qboolean SV_GCStaticPropClass( const char *classname )
{
	return !Q_strcmp( classname, "env_model" ) || !Q_strcmp( classname, "dod_object" );
}

/* A dod_object is a carried satchel/TNT charge when a dod_capture_area of the map asks for its object_group (charlie's tnt, escape's
 * allies_obj, glider's bunkerbomb, jagd's documents, vicenza's tnt). The game spawns those as entities; every other dod_object (charlie's
 * dev42, escape's axis_obj, caen's twelve tnt with no area) stays a static prop and costs no edict. The groups come from a pre-scan of the
 * entity lump (SV_GCScanObjectGroups), run before the census and the spawn loop. */
#define GC_OBJECT_GROUPS_MAX 8
static char gc_object_groups[GC_OBJECT_GROUPS_MAX][32];
static int gc_num_object_groups;

static void SV_GCScanObjectGroups( char *entities )
{
	char key[256], value[256], classname[64], group[32];
	int i;

	gc_num_object_groups = 0;
	while( entities && ( entities = COM_ParseFile( entities, key, sizeof( key ))) != NULL )
	{
		if( key[0] != '{' )
			return;
		classname[0] = group[0] = '\0';
		for( ;; )
		{
			if(( entities = COM_ParseFile( entities, key, sizeof( key ))) == NULL )
				return;
			if( key[0] == '}' && key[1] == '\0' )
				break;
			if(( entities = COM_ParseFile( entities, value, sizeof( value ))) == NULL )
				return;
			if( !Q_strcmp( key, "classname" ))
				Q_strncpy( classname, value, sizeof( classname ));
			else if( !Q_strcmp( key, "area_object_group" ))
				Q_strncpy( group, value, sizeof( group ));
		}
		if( Q_strcmp( classname, "dod_capture_area" ) || !group[0] )
			continue;
		for( i = 0; i < gc_num_object_groups; i++ )
			if( !Q_strcmp( gc_object_groups[i], group ))
				break;
		if( i == gc_num_object_groups && gc_num_object_groups < GC_OBJECT_GROUPS_MAX )
			Q_strncpy( gc_object_groups[gc_num_object_groups++], group, sizeof( gc_object_groups[0] ));
	}
}

static qboolean SV_GCFunctionalObject( const char *classname, const char *group )
{
	int i;

	if( !group || !group[0] || Q_strcmp( classname, "dod_object" ))
		return false;
	for( i = 0; i < gc_num_object_groups; i++ )
		if( !Q_strcmp( gc_object_groups[i], group ))
			return true;
	return false;
}

/* media/gp_<map>.gcp (scripts/bake_props_goldsrc.py): every unnamed
 * env_model / dod_object of the map as instanced display lists with their
 * own textures, drawn by the renderer straight from ARAM on the host and on
 * every client. With it no prop model is loaded at all, so nothing here is
 * capped: the entities are only consumed. */
static qboolean gc_static_prop_pack;
static int gc_static_prop_packed;

static void SV_GCStaticPropsReset( void )
{
	char path[96];

	gc_num_static_props = 0;
	gc_static_prop_nmodels = 0;
	gc_static_prop_deferred = 0;
	gc_static_prop_packed = 0;
	Q_snprintf( path, sizeof( path ), "media/gp_%s.gcp", sv.name );
	gc_static_prop_pack = !Sys_CheckParm( "-gcnoproppack" ) && FS_FileExists( path, false );
}

/* Model index for a static prop. Unique paths are capped like the game's own
 * env_model cap (each lean studio costs MEM1); props past it stay unloaded,
 * as they were when the game deferred them. */
static int SV_GCStaticPropModel( const char *path )
{
	int i;

	for( i = 0; i < gc_static_prop_nmodels; i++ )
		if( !Q_stricmp( gc_static_prop_models[i], path ))
			return SV_ModelIndex( path );
	if( gc_static_prop_nmodels >= GC_STATIC_PROP_MODELS )
		return 0;
	i = pfnPrecacheModel( path );
	if( i > 0 )
		Q_strncpy( gc_static_prop_models[gc_static_prop_nmodels++], path, sizeof( gc_static_prop_models[0] ));
	return i;
}

/* Named map props drawn from the prop pack (charlie's 88s, mortars, radio,
 * pipes: the game's cap of six map models never loaded most of them).  The
 * pack instance carries the ordinal of its entity: the count of named
 * env_model/dod_object with a .mdl, in lump order, which is the order the
 * edicts spawn in (scripts/bake_props_goldsrc.py static_props).  The edict
 * stays for the game's logic and the pack draws the prop while the edict is
 * drawable, so env_render shows and hides the good/destroyed pairs as in
 * retail.  A remote client has no edicts and draws every named prop until
 * the visibility bits are sent to it. */
#define GC_NAMED_PROPS_MAX 255
static short gc_named_prop_edict[GC_NAMED_PROPS_MAX];
static int gc_named_prop_serial[GC_NAMED_PROPS_MAX];
static int gc_named_prop_n;

static void SV_GCIndexNamedProps( void )
{
	int e;

	gc_named_prop_n = 0;
	if( !gc_static_prop_pack )
		return;
	for( e = 1; e < svgame.numEntities && gc_named_prop_n < GC_NAMED_PROPS_MAX; e++ )
	{
		edict_t *ed = SV_EdictNum( e );
		const char *cls, *mdl;
		size_t l;

		if( !SV_IsValidEdict( ed ) || !ed->v.targetname || !ed->v.model )
			continue;
		cls = SV_ClassName( ed );
		if( !SV_GCStaticPropClass( cls ))
			continue;
		mdl = SV_GetString( ed->v.model );
		l = mdl ? Q_strlen( mdl ) : 0;
		if( l < 4 || Q_stricmp( mdl + l - 4, ".mdl" ))
			continue;
		gc_named_prop_serial[gc_named_prop_n] = ed->serialnumber;
		gc_named_prop_edict[gc_named_prop_n++] = (short)e;
	}
	Con_Reportf( "Xash3D GameCube: named props %d indexed for the prop pack\n", gc_named_prop_n );
}

int SV_GCNamedPropVisible( int ord )
{
	edict_t *ed;

	if( sv.state != ss_active || ord < 0 || ord >= gc_named_prop_n )
		return 1;
	ed = SV_EdictNum( gc_named_prop_edict[ord] );
	/* Removed by the game (killtarget), or its slot was given to another entity. */
	if( !SV_IsValidEdict( ed ) || ed->free || ed->serialnumber != gc_named_prop_serial[ord] )
		return 0;
	if( FBitSet( ed->v.effects, EF_NODRAW ))
		return 0;
	if( ed->v.rendermode != kRenderNormal && ed->v.renderamt <= 0.0f )
		return 0;
	return 1;
}

qboolean SV_GCEdictIsPackNamed( const edict_t *ent )
{
	const int e = NUM_FOR_EDICT( ent );

	for( int i = 0; i < gc_named_prop_n; i++ )
	{
		if( gc_named_prop_edict[i] == e )
			return ent->serialnumber == gc_named_prop_serial[i];
	}
	return false;
}

/* If the entity block at *pfile (just after its '{') is an unnamed env_model
 * or dod_object, consume it into the static prop list and return true.
 * Otherwise leave *pfile where it was. */
static qboolean SV_GCTryStaticProp( char **pfile )
{
	char key[256], value[256], model[64], classname[64] = "", group[32] = "";
	char *p = *pfile;
	qboolean is_prop = false, named = false;
	gc_static_prop_t prop;

	/* -gcnostaticprops: spawn them as edicts again (A/B testing). */
	if( !Sys_CheckParm( "-gcworldrender" ) || Sys_CheckParm( "-gcnostaticprops" ) || !p )
		return false;
	memset( &prop, 0, sizeof( prop ));
	prop.scale = 1.0f;
	prop.framerate = 1.0f;
	prop.renderamt = 255;
	model[0] = '\0';
	for( ;; )
	{
		if(( p = COM_ParseFile( p, key, sizeof( key ))) == NULL )
			return false;
		if( key[0] == '}' && key[1] == '\0' )
			break;
		if(( p = COM_ParseFile( p, value, sizeof( value ))) == NULL )
			return false;
		if( !Q_strcmp( key, "classname" ))
		{
			if( !SV_GCStaticPropClass( value ))
				return false;
			Q_strncpy( classname, value, sizeof( classname ));
			is_prop = true;
		}
		else if( !Q_strcmp( key, "object_group" ))
			Q_strncpy( group, value, sizeof( group ));
		else if( !Q_strcmp( key, "targetname" ) && value[0] )
			named = true;
		else if( !Q_strcmp( key, "model" ))
			Q_strncpy( model, value, sizeof( model ));
		else if( !Q_strcmp( key, "origin" ))
			sscanf( value, "%f %f %f", &prop.origin[0], &prop.origin[1], &prop.origin[2] );
		else if( !Q_strcmp( key, "angles" ))
			sscanf( value, "%f %f %f", &prop.angles[0], &prop.angles[1], &prop.angles[2] );
		else if( !Q_strcmp( key, "angle" ))
		{
			/* GoldSrc's "angle": yaw, with -1 up and -2 down. */
			const float a = Q_atof( value );

			if( a == -1.0f ) prop.angles[0] = -90.0f;
			else if( a == -2.0f ) prop.angles[0] = 90.0f;
			else prop.angles[1] = a;
		}
		else if( !Q_strcmp( key, "scale" ) && Q_atof( value ) > 0.0f )
			prop.scale = Q_atof( value );
		else if( !Q_strcmp( key, "framerate" ))
			prop.framerate = Q_atof( value );
		else if( !Q_strcmp( key, "sequence" ))
			prop.sequence = (short)Q_atoi( value );
		else if( !Q_strcmp( key, "skin" ))
			prop.skin = (short)Q_atoi( value );
		else if( !Q_strcmp( key, "body" ))
			prop.body = (short)Q_atoi( value );
		else if( !Q_strcmp( key, "rendermode" ))
			prop.rendermode = (byte)Q_atoi( value );
		else if( !Q_strcmp( key, "renderamt" ))
			prop.renderamt = (byte)Q_atoi( value );
		else if( !Q_strcmp( key, "renderfx" ))
			prop.renderfx = (byte)Q_atoi( value );
		else if( !Q_strcmp( key, "rendercolor" ))
		{
			int r = 0, g = 0, b = 0;

			sscanf( value, "%d %d %d", &r, &g, &b );
			prop.rendercolor.r = (byte)r;
			prop.rendercolor.g = (byte)g;
			prop.rendercolor.b = (byte)b;
		}
	}
	if( !is_prop || named || SV_GCFunctionalObject( classname, group ) || ( !gc_static_prop_pack && gc_num_static_props >= GC_STATIC_PROPS_MAX ))
		return false;

	*pfile = p;
	if( gc_static_prop_pack )
	{
		gc_static_prop_packed++;
		return true;	/* the renderer draws it from the map's prop pack */
	}
	if( model[0] )
		prop.modelindex = (short)SV_GCStaticPropModel( model );
	if( prop.modelindex <= 0 )
	{
		gc_static_prop_deferred++;
		return true;	/* no model (or past the cap): nothing to draw */
	}
	gc_static_props[gc_num_static_props++] = prop;
	return true;
}

/* Send the static props to remote clients in the signon, as GoldSrc sends
 * its static entities (svc_spawnstatic, no edict). The listen host already
 * draws them from gc_static_props and skips these messages; a remote client
 * fills its own copy of the list from them (cl_parse.c). */
static void SV_GCSignonStaticProps( void )
{
	entity_state_t nullstate, state;
	int i, sent = 0;
	size_t before;

	if( svs.maxclients <= 1 || gc_num_static_props <= 0 )
		return;
	before = (size_t)MSG_GetNumBytesWritten( &sv.signon );
	memset( &nullstate, 0, sizeof( nullstate ));
	for( i = 0; i < gc_num_static_props; i++ )
	{
		const gc_static_prop_t *sp = &gc_static_props[i];

		if( MSG_GetNumBytesLeft( &sv.signon ) < 64 )
			break;
		memset( &state, 0, sizeof( state ));
		state.entityType = ENTITY_NORMAL;
		state.modelindex = sp->modelindex;
		VectorCopy( sp->origin, state.origin );
		VectorCopy( sp->angles, state.angles );
		state.scale = sp->scale;
		state.framerate = sp->framerate;
		state.sequence = sp->sequence;
		state.skin = sp->skin;
		state.body = sp->body;
		state.rendermode = sp->rendermode;
		state.renderamt = sp->renderamt;
		state.renderfx = sp->renderfx;
		state.rendercolor = sp->rendercolor;
		MSG_BeginServerCmd( &sv.signon, svc_spawnstatic );
		MSG_WriteDeltaEntity( &nullstate, &state, &sv.signon, true, DELTA_STATIC, sv.time, 0 );
		sent++;
	}
	Con_Reportf( "Xash3D GameCube: static props signon %d/%d (%s)\n", sent, gc_num_static_props,
		Q_memprint( (size_t)MSG_GetNumBytesWritten( &sv.signon ) - before ));
}

/* Pre-scan the entity lump: count the entities that always take an edict
 * (everything but the soft-skipped decoration, classes the game DLL has no
 * spawn function for, and the parity set), and give the parity set what the
 * edict table has left after them, keeping 64 slots for run-time entities. */
static void SV_GCBudgetParityEntities( const char *mapname, char *entities )
{
	char key[2048], value[2048], classname[64];
	int total = 0, parity = 0, optional = 0, nofunc = 0, statics = 0, must;
	static gc_census_t census_must[GC_CENSUS_MAX], census_parity[GC_CENSUS_MAX];
	int n_must = 0, n_parity = 0;
	qboolean named;

	int tier_count[GC_PARITY_TIERS] = { 0, 0, 0 }, baked = 0, t, left;
	char object_group[32];

	SV_GCScanObjectGroups( entities );
	gc_parity_kept = 0;
	gc_parity_budget = 0x7fffffff;
	for( t = 0; t < GC_PARITY_TIERS; t++ )
	{
		gc_parity_tier_kept[t] = 0;
		gc_parity_tier_budget[t] = 0x7fffffff;
	}
	if( !entities || !Sys_CheckParm( "-gcworldrender" ))
		return;
	while(( entities = COM_ParseFile( entities, key, sizeof( key ))) != NULL )
	{
		if( key[0] != '{' )
			return;	/* malformed: leave it to the real parser */
		classname[0] = object_group[0] = '\0';
		named = false;
		for( ;; )
		{
			if(( entities = COM_ParseFile( entities, key, sizeof( key ))) == NULL )
				return;
			if( key[0] == '}' && key[1] == '\0' )
				break;
			if(( entities = COM_ParseFile( entities, value, sizeof( value ))) == NULL )
				return;
			if( !Q_strcmp( key, "classname" ))
				Q_strncpy( classname, value, sizeof( classname ));
			else if( !Q_strcmp( key, "targetname" ) && value[0] )
				named = true;
			else if( !Q_strcmp( key, "object_group" ))
				Q_strncpy( object_group, value, sizeof( object_group ));
		}
		if( !classname[0] || !Q_strcmp( classname, "worldspawn" ))
			continue;
		total++;
		if( SV_GCStaticPropClass( classname ) && !named && !SV_GCFunctionalObject( classname, object_group ) && !Sys_CheckParm( "-gcnostaticprops" ))
		{
			statics++;
			continue;
		}
		if( SV_GCBakedIllusionary( classname, named ))
		{
			baked++;
			continue;
		}
		if( SV_GCParityEntity( classname )
			|| (( !Q_strcmp( classname, "light" ) || !Q_strcmp( classname, "light_spot" )) && named ))
		{
			parity++;
			tier_count[SV_GCParityTier( classname )]++;
			SV_GCCensusAdd( census_parity, &n_parity, classname );
		}
		else if( SV_GCCapFacesOptionalEntity( NULL, classname ))
			optional++;
		else if( !SV_GetEntityClass( classname ))
			nofunc++;
		else
			SV_GCCensusAdd( census_must, &n_must, classname );
	}
	must = total - parity - optional - nofunc - statics - baked;
	gc_parity_budget = SV_GCMapEdictCap() - SV_GCParityRuntimeReserve() - ( svs.maxclients + 1 ) - must;
	if( gc_parity_budget < 0 || Sys_CheckParm( "-gcnoparity" ))
		gc_parity_budget = 0;	/* -gcnoparity: A/B testing */
	/* Walls first, then map logic, then lights. */
	for( t = 0; t < GC_PARITY_TIERS; t++ )
		gc_parity_tier_count[t] = tier_count[t];
	for( t = 0, left = gc_parity_budget; t < GC_PARITY_TIERS; t++ )
	{
		gc_parity_tier_budget[t] = Q_min( tier_count[t], left );
		left -= gc_parity_tier_budget[t];
	}
	Con_Reportf( "Xash3D GameCube: %s entities=%d always=%d parity=%d budget=%d optional=%d no-spawn=%d static-props=%d (edicts %d, run-time reserve %d)\n",
		mapname, total, must, parity, gc_parity_budget, optional, nofunc, statics, GI->max_edicts, SV_GCParityRuntimeReserve( ));
	Con_Reportf( "Xash3D GameCube: %s parity tiers walls %d/%d logic %d/%d lights %d/%d, baked illusionary %d\n",
		mapname, gc_parity_tier_budget[0], tier_count[0], gc_parity_tier_budget[1], tier_count[1],
		gc_parity_tier_budget[2], tier_count[2], baked );
	SV_GCCensusReport( mapname, "always", census_must, n_must );
	SV_GCCensusReport( mapname, "parity", census_parity, n_parity );
}

/* Consume one `{ ... }` entity block without allocating an edict. */
static qboolean SV_GCSkipBraceEntity( char **pfile )
{
	char token[2048];

	if( !pfile || !*pfile )
		return false;
	/* Walk key/value pairs: a value such as "{CRACK4" (a texture name on
	 * dod_charlie's func_walls) is not a brace, so counting every token that
	 * starts with one read on to EOF and Host_Error'd the load. */
	for( ;; )
	{
		if(( *pfile = COM_ParseFile( *pfile, token, sizeof( token ))) == NULL )
			return false;
		if( token[0] == '}' && token[1] == '\0' )
			return true;
		if(( *pfile = COM_ParseFile( *pfile, token, sizeof( token ))) == NULL )
			return false;
	}
}

/* G433: Replace policy-based entity inhibition with measured budgeting
 * Check if entity should be inhibited based on memory budget.
 * Returns true if entity should be inhibited. */
static qboolean SV_GCMapCannotFitEntity( const char *classname, size_t entity_index )
{
	size_t entity_size;
	qboolean over_budget;
	
	if( COM_StringEmpty( classname ))
		return false;
	
	/* Check if we're already over budget */
	over_budget = GC_MemBudgetExceeded();
	
	if( over_budget )
	{
		/* Estimate entity memory usage */
		entity_size = GC_EntityEstimateSize();
		
		/* Check if we can afford to spawn this entity */
		if( !GC_MemBudgetEnforce( entity_size, "entity_spawn" ))
		{
			/* Do not silently omit gameplay entities: the caller aborts this map load. */
			if( entity_index >= 90 && ( entity_index & 63 ) == 0 )
				Con_Reportf( S_WARN "Xash3D GameCube: entity budget failure entity=%d classname=%s\n",
					entity_index, classname );
			return true;
		}
	}
	return false;
}
#endif

/*
====================
SV_ParseEdict

Parses an edict out of the given string, returning the new position
ed should be a properly initialized empty edict.
====================
*/
static qboolean SV_ParseEdict( char **pfile, edict_t *ent, int entity_index )
{
	KeyValueData	pkvd[256]; // per one entity
	qboolean		adjust_origin = false, customentity;
	int		numpairs = 0;
	const char	*classname = NULL;

#if XASH_GAMECUBE
	/* KeyValue strings are temporary: the normal path frees them after each
	 * callback. The fallback slab has the same lifetime, one entity at a time. */
	gc_kv_slab_used = 0;
#endif

	// go through all the dictionary pairs
	while( 1 )
	{
		string	keyname;
		char	value[2048];
		int len;

		// parse key
		if(( *pfile = COM_ParseFile( *pfile, keyname, sizeof( keyname ))) == NULL )
		{
#if XASH_GAMECUBE
			/* Tip-starved nest hops can truncate the entities lump (c1a1c
			 * after UC chain, tip≈12 KiB, probe 20261109-104922). Skip the
			 * rest of this edict instead of Host_Error'ing the campaign. */
			Con_Reportf( S_WARN "Xash3D GameCube: %s EOF without closing brace; skip edict tip=%s\n",
				__func__, Q_memprint( GC_MemHeapFreeBytes() ));
			return false;
#else
			Host_Error( "%s: EOF without closing brace\n", __func__ );
#endif
		}

		if( keyname[0] == '}' )
			break; // end of desc

		// parse value
		if(( *pfile = COM_ParseFile( *pfile, value, sizeof( value ))) == NULL )
		{
#if XASH_GAMECUBE
			Con_Reportf( S_WARN "Xash3D GameCube: %s EOF without closing brace; skip edict tip=%s\n",
				__func__, Q_memprint( GC_MemHeapFreeBytes() ));
			return false;
#else
			Host_Error( "%s: EOF without closing brace\n", __func__ );
#endif
		}

		if( value[0] == '}' )
		{
#if XASH_GAMECUBE
			Con_Reportf( S_WARN "Xash3D GameCube: %s closing brace without data; skip edict\n",
				__func__ );
			return false;
#else
			Host_Error( "%s: closing brace without data\n", __func__ );
#endif
		}

#if XASH_GAMECUBE
		if( SV_GCMapEntityDiagVerbose() && entity_index >= 700 && ( numpairs & 3 ) == 0 )
			Con_Reportf( "Xash3D GameCube: entity kv pair=%d entity=%d key=%s\n",
				numpairs, entity_index, keyname );
#endif

		// ignore attempts to set empty key or value
		// "wad" field is already handled
		if( !keyname[0] || !value[0] || !Q_strcmp( keyname, "wad" ))
			continue;

		// keynames with a leading underscore are used for
		// utility comments and are immediately discarded by engine
		if( FBitSet( world.flags, FWORLD_SKYSPHERE ) && keyname[0] == '_' )
			continue;

		// classname must be first
		if( !Q_strcmp( keyname, "classname" ))
		{
#if XASH_DODGC_NETWORK
			/* Team spawns keep their retail classname when the game DLL
			 * exports it. A DLL that only knows DM starts gets them as
			 * info_player_deathmatch, with the side kept in v.team
			 * (1 Allies, 2 Axis) so spawns stay on the right side. */
			int spawn_team = 0;

			if( !Q_strcmp( value, "info_player_allies" ))
				spawn_team = 1;
			else if( !Q_strcmp( value, "info_player_axis" ))
				spawn_team = 2;
			if( spawn_team )
			{
				ent->v.team = spawn_team;
				if( !SV_GetEntityClass( value ))
					Q_strncpy( value, "info_player_deathmatch", sizeof( value ));
			}
#endif
			KeyValueData kvd = {
				.szClassName = NULL,
				.szKeyName = keyname,
				.szValue = value,
				.fHandled = false
			};

			// don't allow double classnames
			if( classname != NULL )
				continue;

			svgame.dllFuncs.pfnKeyValue( ent, &kvd );

			// ideally, all game dlls should handle classname.
			// throw an error for now, improve the logic if it causes
			// compatibility issues with Xash-based games
			if( !kvd.fHandled )
				Host_Error( "%s: game didn't handled \"%s\" classname\n", __func__,	value );

			// this lets game dll override custom entity classname
			// to something bogus that's exported in game dll
			classname = SV_GetString( ent->v.classname );
			continue;
		}

		// GoldSrc removes trailing spaces
		// but does this after sucking out classname
		// which doesn't have similar check
		for( len = Q_strlen( keyname ); len > 0 && keyname[len - 1] == ' '; len-- )
			keyname[len - 1] = '\0';

		// create keyvalue strings
		pkvd[numpairs].szClassName = (char*)""; // unknown at this moment
		pkvd[numpairs].szKeyName = SV_GCCopyKeyValue( keyname );
		pkvd[numpairs].szValue = SV_GCCopyKeyValue( value );
		pkvd[numpairs].fHandled = false;
		if( !pkvd[numpairs].szKeyName || !pkvd[numpairs].szValue )
		{
			SV_FreeKeyValueStrings( pkvd, numpairs + 1 );
			Host_Error( "%s: unable to store keyvalues for entity %d\n", __func__, entity_index );
			return false;
		}
		numpairs++;

		if( numpairs >= ARRAYSIZE( pkvd ))
		{
			if( classname )
				Con_Printf( S_ERROR "%s: too many keyvalue pairs for %s!\n", __func__, classname );
			else Con_Printf( S_ERROR "%s: too many keyvalue pairs!\n", __func__ );
			break;
		}
	}

	if( classname == NULL )
	{
		// release allocated strings
		SV_FreeKeyValueStrings( pkvd, numpairs );
		Host_Error( "%s: entity %d has no classname\n", __func__, entity_index );
		return false;
	}


#if XASH_GAMECUBE
	/* Budget telemetry only — aborting mid-map omits the rest of HL1. Soft-skip
	 * happens via private-data miss below when tip MEM1 truly cannot serve. */
	if( SV_GCMapSmokeRoute() && SV_GCMapCannotFitEntity( classname, entity_index )
		&& ( entity_index & 31 ) == 0 )
		Con_Reportf( S_WARN "Xash3D GameCube: entity budget pressure entity=%d class=%s\n",
			entity_index, classname );
#endif

#if XASH_GAMECUBE
	if( SV_GCMapEntityDiagVerbose() && entity_index >= 700 )
		Con_Reportf( "Xash3D GameCube: entity private begin=%d class=%s pairs=%d\n",
			entity_index, classname, numpairs );
#endif
	ent = SV_AllocPrivateData( ent, ent->v.classname, &customentity );
#if XASH_GAMECUBE
	if( SV_GCMapEntityDiagVerbose() && entity_index >= 700 )
		Con_Reportf( "Xash3D GameCube: entity private end=%d class=%s ok=%d\n",
			entity_index, classname, SV_IsValidEdict( ent ) && !FBitSet( ent->v.flags, FL_KILLME ));
#endif

	if( !SV_IsValidEdict( ent ) || FBitSet( ent->v.flags, FL_KILLME ))
	{
		/* Soft-miss under memopt already freed the edict and logged — keep
		 * parsing so one tip-heap brush miss does not unload the whole map. */
#if XASH_GAMECUBE
		if( GC_MapLoadMemoryOpt() )
		{
			SV_FreeKeyValueStrings( pkvd, numpairs );
			Con_Reportf( S_WARN "Xash3D GameCube: entity %d (%s) skipped after private-data miss\n",
				entity_index, classname );
			return true;
		}
#endif
		SV_FreeKeyValueStrings( pkvd, numpairs );
		Host_Error( "%s: entity %d (%s) rejected during private-data initialization (free=%d flags=%x)\n",
			__func__, entity_index, classname, ent ? ent->free : -1, ent ? ent->v.flags : 0 );
		return false;
	}

	if( customentity )
	{
		KeyValueData kvd = {
			.szClassName = (char *)"custom",
			.szKeyName = (char *)"customclass",
			.szValue = (char *)classname,
			.fHandled = false
		};

		svgame.dllFuncs.pfnKeyValue( ent, &kvd );
		// no fHandled check, GoldSrc behavior
	}

#ifdef HACKS_RELATED_HLMODS
	// chemical existence have broked changelevels
	if( !Q_stricmp( GI->gamefolder, "ce" ))
	{
	 	if( !Q_stricmp( sv.name, "ce08_02" ) && !Q_stricmp( classname, "info_player_start_force" ))
			adjust_origin = true;
	}
#endif

	for( int i = 0; i < numpairs; i++ )
	{
		char *keyname, *value;
		char temp[MAX_VA_STRING];

#if 0 // this is stupid bug in GoldSrc, disable
		if( !Q_strcmp( pkvd[i].szValue, classname ))
			continue;
#endif

		if( !Q_strcmp( pkvd[i].szKeyName, "angle" ))
		{
			float	flYawAngle = Q_atof( pkvd[i].szValue );

			SV_FreeKeyValueString( pkvd[i].szKeyName ); // will be replaced with 'angles'
			SV_FreeKeyValueString( pkvd[i].szValue );
			pkvd[i].szKeyName = SV_GCCopyKeyValue( "angles" );
			keyname = pkvd[i].szKeyName;

			if( flYawAngle >= 0.0f )
			{
				Q_snprintf( temp, sizeof( temp ), "%g %g %g", ent->v.angles[0], flYawAngle, ent->v.angles[2] );
				pkvd[i].szValue = SV_GCCopyKeyValue( temp );
			}
			else if( flYawAngle == -1.0f )
				pkvd[i].szValue = SV_GCCopyKeyValue( "-90 0 0" );
			else if( flYawAngle == -2.0f )
				pkvd[i].szValue = SV_GCCopyKeyValue( "90 0 0" );
			else pkvd[i].szValue = SV_GCCopyKeyValue( "0 0 0" ); // technically an error
			value = pkvd[i].szValue;
		}
		else if( adjust_origin && !Q_strcmp( pkvd[i].szKeyName, "origin" ))
		{
			char   *pstart = pkvd[i].szValue;
			vec3_t origin;

			COM_ParseVector( &pstart, origin, 3 );
			SV_FreeKeyValueString( pkvd[i].szValue );

			Q_snprintf( temp, sizeof( temp ), "%g %g %g", origin[0], origin[1], origin[2] - 16.0f );
			pkvd[i].szValue = SV_GCCopyKeyValue( temp );
			value = pkvd[i].szValue;
		}

		// do not leak memory if game overwritten these pointers
		keyname = pkvd[i].szKeyName;
		value = pkvd[i].szValue;
		if( !keyname || !value )
		{
			SV_FreeKeyValueString( keyname );
			SV_FreeKeyValueString( value );
			Host_Error( "%s: unable to transform keyvalues for entity %d\n", __func__, entity_index );
			return false;
		}

		pkvd[i].szClassName = (char *)classname;
		/* light_environment: "pitch" overrides the pitch of "angles" whatever
		 * the key order (the compile tools read it that way). dod_charlie
		 * writes pitch first, so "angles" reset it to 0 and the sun lay flat. */
		if( !Q_strcmp( classname, "light_environment" ) && !Q_strcmp( keyname, "pitch" ))
		{
			int k;

			for( k = i + 1; k < numpairs; k++ )
				if( !Q_strcmp( pkvd[k].szKeyName, "angles" ) || !Q_strcmp( pkvd[k].szKeyName, "angle" ))
					break;
			if( k < numpairs )
			{
				/* Swap it behind the later angles key; handled there. */
				KeyValueData tmp = pkvd[i];

				pkvd[i] = pkvd[k];
				pkvd[k] = tmp;
				i--;
				continue;
			}
		}
		svgame.dllFuncs.pfnKeyValue( ent, &pkvd[i] );

		SV_FreeKeyValueString( keyname );
		SV_FreeKeyValueString( value );
	}
	return true;
}

/*
================
SV_LoadFromFile

The entities are directly placed in the array, rather than allocated with
ED_Alloc, because otherwise an error loading the map would have entity
number references out of order.

Creates a server's entity / program execution context by
parsing textual entity definitions out of an ent file.
================
*/
static void SV_LoadFromFile( const char *mapname, char *entities )
{
	char	token[2048];
	qboolean	create_world = true;
	edict_t	*ent;

	Assert( entities != NULL );
#if XASH_GAMECUBE
	SV_GCCampaignScanEntities( mapname, entities );
	/* The BSP loader reserves private-data overflow only for ≥64 KiB entity
	 * lumps. c1a2c's lump is smaller, yet its own entities plus the ones a
	 * transition restores overran the 128 KiB slab, and an ammo_glockclip
	 * was constructed into a NULL block. On the World DL route the world is
	 * fully loaded by now and the arena tail above it is free (the live
	 * surface table it was sized for is never built), so reserve here.
	 * Start above the tail peak, not the highwater: a lean load lowers the
	 * highwater to 0 while the world-texture carves above it stay live. */
	if( GC_MenuRunsServer( ))
	{
		extern void Mod_GCWorldCanaryCheck( const char *when );
		Mod_GCWorldCanaryCheck( "after load, before arena claims" );
	}
	if( GC_MenuRunsServer() && !SV_GCPrivateOverflowReserved())
	{
		SV_GCReservePrivateOverflow( GC_MapArenaFind( GC_ENTITY_OVERFLOW_BYTES ),
			GC_ENTITY_OVERFLOW_BYTES );
		if( !SV_GCPrivateOverflowReserved())
			Con_Reportf( S_WARN "Xash3D GameCube: entity overflow unavailable at spawn (tail high-water %s)\n",
				Q_memprint( GC_MapLoadBufferTailHighwater()));
	}
	if( GC_MenuRunsServer( ))
		Con_Reportf( "Xash3D GameCube: arena budget map=%s entity_overflow=%s arena_tail_left=%s\n", mapname,
			SV_GCPrivateOverflowReserved() ? "64 Kb" : "none",
			Q_memprint( GC_MapArenaLargestGap()));
	// the world's .mcol collision claims its arena gap before the packet ring sizes itself to what is left
	PM_WorldMesh( sv.worldmodel );
	SV_GCSizePacketEntities();
	gc_soundent_fallback_used = false;
	gc_ent_priv_slab_used = 0;
	memset( gc_ent_priv_slab_bits, 0, sizeof( gc_ent_priv_slab_bits ));
#if XASH_DODGC_NETWORK
	gc_box_priv_used = 0;
#endif
	gc_ent_priv_slab_hits = 0;
	memset( gc_ent_priv_slab_size, 0, sizeof( gc_ent_priv_slab_size ));
	gc_kv_slab_used = 0;
	SV_GCStaticPropsReset();
	SV_GCBudgetParityEntities( mapname, entities );
	/* The table is per map load (changelevel, restart, save load all come through here): say how the previous one ended. */
	SV_GCLazyReport( "previous map table", SV_GCLazyLogAll());
	LazyLogic_Reset();
	memset( gc_lazy_class_spawned, 0, sizeof( gc_lazy_class_spawned ));
	gc_lazy_logs = gc_lazy_fail_logs = gc_lazy_fail_seen = 0;
	gc_lazy_active = SV_GCLazyLogicCvar() && Sys_CheckParm( "-gcworldrender" );
	gc_tip_kept = gc_tip_skipped = 0;
#endif

	// user dll can override spawn entities function (Xash3D extension)
	if( !svgame.physFuncs.SV_LoadEntities || !svgame.physFuncs.SV_LoadEntities( mapname, entities ))
	{
		int inhibited = 0;
		int entity_index = 0;
#if XASH_GAMECUBE
		int gc_cf_opt_skip = 0;
		const char *gc_ents_base = entities;
		const char *gc_blk = NULL;
#endif

		// parse ents
		while(( entities = COM_ParseFile( entities, token, sizeof( token ))) != NULL )
		{
			int spawn_result;

			if( token[0] != '{' )
				Host_Error( "%s: found %s when expecting {\n", __func__, token );

#if XASH_GAMECUBE
			/* Key/value copies are only live for this entity's parse+spawn.
			 * Without a per-entity rewind the 8 KiB slab fills mid-map and
			 * copystring stalls forever on fragmented tip (tip-flash-fix2
			 * hung after edict≈186 / mip trim; dod_donner finished earlier). */
			gc_kv_slab_used = 0;
#endif
			if( create_world )
			{
				create_world = false;
				ent = SV_EdictNum( 0 ); // already initialized
			}
#if XASH_GAMECUBE
			else if( SV_GCTryStaticProp( &entities ))
			{
				entity_index++;
				continue;
			}
#endif
			else ent = SV_AllocEdict();
#if XASH_GAMECUBE
			/* CapFaces tip: no free edict — skip remaining brace blocks. */
			if( !ent )
			{
				if( !SV_GCSkipBraceEntity( &entities ))
					Host_Error( "%s: CapFaces edict tip mid-entity\n", __func__ );
				inhibited++;
				entity_index++;
				continue;
			}
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
				Con_Reportf( "Xash3D GameCube: entity alloc end=%d edict=%d\n",
					entity_index, NUM_FOR_EDICT( ent ));
			if( SV_GCMapEntityDiagVerbose() && (( entity_index >= 200 && entity_index <= 210 ) || entity_index <= 20 ))
				Con_Reportf( "Xash3D GameCube: entity loop edict done=%d edict=%d\n", entity_index, NUM_FOR_EDICT( ent ));
			/* Sparse under fullphysics (every 64) so MAP_READY can clear EXI. */
			if( SV_GCMapSmokeRoute()
				&& ( entity_index & ( Sys_CheckParm( "-gcfullphysics" ) ? 63 : 31 )) == 0 )
				Con_Reportf( "Xash3D GameCube: entity spawn progress=%d\n", entity_index );
			if( SV_GCMapSmokeRoute() && entity_index >= 160 && entity_index <= 220 )
				Con_Reportf( "Xash3D GameCube: entity alloc/parse begin=%d edict=%d heap_free=%s\n",
					entity_index, NUM_FOR_EDICT( ent ), Q_memprint( GC_MemHeapFreeBytes() ));
#endif

			if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
				Con_Reportf( "Xash3D GameCube: entity parse begin=%d\n", entity_index );
#if XASH_GAMECUBE
			gc_blk = entities;	/* just after this entity's '{' */
#endif
			if( !SV_ParseEdict( &entities, ent, entity_index++ ))
			{
#if XASH_GAMECUBE
				/* Tip-starved nest (c1a1c 20261109-112301): truncated entities
				 * lump — free this edict and stop parsing; keep the map. */
				Con_Reportf( S_WARN "Xash3D GameCube: %s entity %d parse failed; stop entity load tip=%s\n",
					__func__, entity_index - 1, Q_memprint( GC_MemHeapFreeBytes() ));
				if( ent && !ent->free && NUM_FOR_EDICT( ent ) != 0 )
					SV_FreeEdict( ent );
				inhibited++;
				break;
#else
				Host_Error( "%s: entity %d failed to parse or initialize; aborting map load instead of silently omitting it\n",
					__func__, entity_index - 1 );
				return;
#endif
			}
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
				Con_Reportf( "Xash3D GameCube: entity parse end=%d class=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			if( SV_GCMapEntityDiagVerbose() && (( entity_index - 1 ) & 31 ) == 0 )
				Con_Reportf( "Xash3D GameCube: entity parsed=%d classname=%s\n",
					entity_index - 1, SV_ClassName( ent ));

#if XASH_GAMECUBE
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
				Con_Reportf( "Xash3D GameCube: entity loading pulse begin=%d class=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			GC_LoadingOverlayPulse();
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
				Con_Reportf( "Xash3D GameCube: entity loading pulse end=%d class=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			if( SV_GCMapEntityDiagVerbose() )
			{
				const char *spawn_class = SV_ClassName( ent );
				if( entity_index == 257 )
					Con_Reportf( "Xash3D GameCube: entity budget check begin=%d class=%s\n",
						entity_index - 1, spawn_class );

				if( entity_index >= 64 && entity_index <= 90 )
					Con_Reportf( "Xash3D GameCube: entity spawn parsed=%d class=%s edict=%d\n",
						entity_index - 1, spawn_class, NUM_FOR_EDICT( ent ));

				if( SV_GCMapCannotFitEntity( spawn_class, entity_index )
					&& ( entity_index & 31 ) == 0 )
					Con_Reportf( S_WARN "Xash3D GameCube: spawn budget pressure entity=%d class=%s\n",
						entity_index - 1, spawn_class );
				if( entity_index == 257 )
					Con_Reportf( "Xash3D GameCube: entity budget check end=%d class=%s\n",
						entity_index - 1, spawn_class );
			}
			else if( SV_GCMapSmokeRoute() && Sys_CheckParm( "-gcfullphysics" ))
			{
				const char *spawn_class = SV_ClassName( ent );

				if( SV_GCMapCannotFitEntity( spawn_class, entity_index )
					&& ( entity_index & 63 ) == 0 )
					Con_Reportf( S_WARN "Xash3D GameCube: spawn budget pressure entity=%d class=%s\n",
						entity_index - 1, spawn_class );
			}
#endif

			if( deathmatch.value && FBitSet( host.bugcomp, BUGCOMP_SPAWNFLAG_NOT_DEATHMATCH ) && FBitSet( ent->v.spawnflags, SF_NOT_DEATHMATCH ))
			{
				SV_FreeEdict( ent );
				inhibited++;
				continue;
			}

#if XASH_GAMECUBE
			/* Progressive CapFaces: drop decorative ents early so players /
			 * triggers / doors keep tip slots on dense maps (caen 621>460). */
			if( Sys_CheckParm( "-gcworldrender" )
				&& SV_GCCapFacesOptionalEntity( ent, SV_ClassName( ent )))
			{
				if( gc_cf_opt_skip < 12 )
				{
					Con_Reportf( "Xash3D GameCube: CapFaces soft-skip optional entity=%d class=%s\n",
						entity_index - 1, SV_ClassName( ent ));
				}
				gc_cf_opt_skip++;
				/* Lazy logic: keep where this one's text is, spawn it when something looks its name up. */
				if( gc_lazy_active && ent->v.targetname && gc_blk && SV_GCLazyEligibleClass( SV_ClassName( ent )))
				{
					const char *tn = SV_GetString( ent->v.targetname );

					if( tn && tn[0] )
						LazyLogic_Add( LazyLogic_Hash( tn ), (uint32_t)( gc_blk - gc_ents_base ), (uint32_t)( entities - gc_blk ));
				}
				SV_FreeEdict( ent );
				inhibited++;
				continue;
			}
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 64 && entity_index <= 90 )
				Con_Reportf( "Xash3D GameCube: entity spawn call begin=%d class=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			if( SV_GCMapEntityDiagVerbose() && entity_index == 257 )
				Con_Reportf( "Xash3D GameCube: entity spawn call begin=%d class=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			/* tip-flash hang window after func_tank / mip-trim (~160–190). */
			if( SV_GCMapSmokeRoute() && entity_index >= 160 && entity_index <= 220 )
				Con_Reportf( "Xash3D GameCube: entity spawn call begin=%d class=%s heap_free=%s\n",
					entity_index - 1, SV_ClassName( ent ), Q_memprint( GC_MemHeapFreeBytes() ));
			/* pfnSpawn can stall forever on tip MEM1 (c2a2b1 entity 183
			 * func_breakable tip≈4.7 KiB probe 20261109-120204). Soft-stop
			 * before the call so nest hops can continue.
			 * Always allow worldspawn (entity 0) — kraftstoff/escape tip≈7 KiB
			 * after CapFaces spat mount was aborting the whole map before
			 * densify could run. */
			if( entity_index > 1 && GC_MemHeapFreeBytes() <
				( !Q_strnicmp( sv.name, "dod_", 4 ) ? 2u * 1024u : 8u * 1024u ))
			{
				static int gc_starved_logged;

				if( !SV_GCEntityKeptWhenStarved( SV_ClassName( ent )))
				{
					/* Skip this entity and keep going: the spawn points and capture
					 * points further down the lump must still load. */
					gc_tip_skipped++;
					if( gc_starved_logged++ < 8 )
						Con_Reportf( S_WARN "Xash3D GameCube: %s tip-starved before spawn entity=%d class=%s tip=%s; skipping\n",
							__func__, entity_index - 1, SV_ClassName( ent ),
							Q_memprint( GC_MemHeapFreeBytes() ));
					if( ent && !ent->free && NUM_FOR_EDICT( ent ) != 0 )
						SV_FreeEdict( ent );
					inhibited++;
					continue;
				}
				gc_tip_kept++;
			}
#endif
			spawn_result = svgame.dllFuncs.pfnSpawn( ent );
#if XASH_GAMECUBE
			if( SV_GCMapEntityDiagVerbose() && entity_index >= 64 && entity_index <= 90 )
				Con_Reportf( "Xash3D GameCube: entity spawn call end=%d class=%s result=%d\n",
					entity_index - 1, SV_ClassName( ent ), spawn_result );
			if( SV_GCMapEntityDiagVerbose() && entity_index == 257 )
				Con_Reportf( "Xash3D GameCube: entity spawn call end=%d class=%s result=%d\n",
					entity_index - 1, SV_ClassName( ent ), spawn_result );
			if( SV_GCMapSmokeRoute() && entity_index >= 160 && entity_index <= 220 )
				Con_Reportf( "Xash3D GameCube: entity spawn call end=%d class=%s result=%d\n",
					entity_index - 1, SV_ClassName( ent ), spawn_result );
#endif
			if( spawn_result == -1 )
			{
				// game rejected the spawn
				if( !FBitSet( ent->v.flags, FL_KILLME ))
				{
					SV_FreeEdict( ent );
					inhibited++;
				}
			}
#if XASH_GAMECUBE
			else if( SV_GCMapEntityDiagVerbose() && entity_index >= 90 && ( entity_index & 15 ) == 0 )
			{
				Con_Reportf( "Xash3D GameCube: entity spawn done=%d classname=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			}
			else if( SV_GCMapEntityDiagVerbose() && entity_index >= 400 )
			{
				Con_Reportf( "Xash3D GameCube: entity spawn done=%d classname=%s\n",
					entity_index - 1, SV_ClassName( ent ));
			}
#endif
		}

		Con_DPrintf( "\n%i entities inhibited\n", inhibited );
#if XASH_GAMECUBE
		/* Menu New Game: which studio-model actors this map spawned. */
		if( GC_MenuRunsServer())
		{
			int e, n = 0;

			for( e = 1; e < svgame.numEntities && n < 32; e++ )
			{
				edict_t *ed = SV_EdictNum( e );
				const char *cn, *mdl;

				if( ed->free )
					continue;
				cn = SV_ClassName( ed );
				mdl = SV_GetString( ed->v.model );
				if( Q_strnicmp( cn, "monster_", 8 ) && Q_strnicmp( cn, "cycler", 6 )
					&& Q_stricmp( cn, "env_model" ) && !Q_stristr( mdl, ".mdl" ))
					continue;
				n++;
				Con_Reportf( "Xash3D GameCube: npc sv map=%s edict=%d class=%s name=%s model=%s org=%.0f %.0f %.0f seq=%d fr=%.2f move=%d solid=%d think=%.2f priv=%d\n",
					sv.name, e, cn, SV_GetString( ed->v.targetname ), mdl,
					ed->v.origin[0], ed->v.origin[1], ed->v.origin[2], ed->v.sequence,
					ed->v.framerate, ed->v.movetype, ed->v.solid, ed->v.nextthink,
					ed->pvPrivateData ? 1 : 0 );
			}
		}
		Con_Reportf( "Xash3D GameCube: entity spawn complete; game-rejected=%d\n", inhibited );
		SV_GCReportTipSpawn();
		Con_Reportf( "Xash3D GameCube: static props %d drawn from %d models, %d without a model, %d in the prop pack; edicts in use %d\n",
			gc_num_static_props, gc_static_prop_nmodels, gc_static_prop_deferred, gc_static_prop_packed, svgame.numEntities );
		SV_GCIndexNamedProps();
		SV_GCSignonStaticProps();
		SYS_Report( "Xash3D GameCube: entity spawn complete; game-rejected=%d\n", inhibited );
#endif
	}

	// reset world origin and angles for some reason
	VectorClear( svgame.edicts->v.origin );
	VectorClear( svgame.edicts->v.angles );
}

/*
==============
SpawnEntities

Creates a server's entity / program execution context by
parsing textual entity definitions out of an ent file.
==============
*/
void SV_SpawnEntities( const char *mapname )
{
	edict_t	*ent;

	// reset misc parms
	Cvar_Reset( "sv_zmax" );
	Cvar_Reset( "sv_wateramp" );
	Cvar_Reset( "sv_wateralpha" );

	// reset sky parms
	Cvar_Reset( "sv_skycolor_r" );
	Cvar_Reset( "sv_skycolor_g" );
	Cvar_Reset( "sv_skycolor_b" );
	Cvar_Reset( "sv_skyvec_x" );
	Cvar_Reset( "sv_skyvec_y" );
	Cvar_Reset( "sv_skyvec_z" );
	Cvar_Reset( "sv_skyname" );

	ent = SV_EdictNum( 0 );
	if( ent->free ) SV_InitEdict( ent );
	ent->v.model = SV_MakeString( sv.model_precache[1] );
	ent->v.modelindex = WORLD_INDEX; // world model
	ent->v.solid = SOLID_BSP;
	ent->v.movetype = MOVETYPE_PUSH;
	svgame.movevars.fog_settings = 0;

	svgame.globals->maxEntities = GI->max_edicts;
	svgame.globals->mapname = SV_MakeString( sv.name );
	svgame.globals->startspot = SV_MakeString( sv.startspot );
	svgame.globals->time = sv.time;

#if XASH_GAMECUBE
	/* G329/G369: reclaim ImageLib + Capture-time FatPVS extras before
	 * CSoundEnt so tram/denser BSP can finish entity spawn. */
	if( Sys_CheckParm( "-gcmap" ) || Sys_CheckParm( "-gcnewgame" )
		|| Sys_CheckParm( "-gcmenuplaystart" ) || GC_MapLoadMemoryOpt() )
	{
		Image_GCPurgeDecodeScratch();
		if( host.imagepool )
			Mem_EmptyPool( host.imagepool );
		GC_ReclaimFatPVSBeforeEntitySpawn();
		gc_soundent_fallback_used = false;
		Con_Reportf( "Xash3D GameCube: pre-entity memory trim\n" );
		GC_MemSample( "pre-entity spawn" );
		/* Promote allowlisted NPC/view meshes while MEM1 is still coherent.
		 * Spawn reads studiohdr for eye positions; stubs hung denser maps. */
		Mod_GCLoadPreEntityStudios();
	}
#endif

	// spawn the rest of the entities on the map
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: entity lump spawn begin\n" );
#endif
	SV_LoadFromFile( mapname, sv.worldmodel->entities );
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: entity lump spawn ready\n" );
	SYS_Report( "Xash3D GameCube: entity lump spawn ready\n" );
	GCube_AppendSwissEvidence( "entity lump spawn ready" );
	GCube_ArmSwissQuit();
	if( Sys_CheckParm( "-gcnewgame" ))
	{
		SV_GCPlaceNewGameTrackTrains();
		GC_BakeDeferredNewGameCapFaces();
	}
	/* Menu: place *12 then bake CapFaces + tram cabin while BSP edges live.
	 * When the real server runs, func_tracktrain places itself on its path. */
	if( Sys_CheckParm( "-gcmenuplaystart" ))
	{
		if( !GC_MenuRunsServer() )
			SV_GCPlaceNewGameTrackTrains();
		GC_BakeMenuNewGameCapFacesNoPVS();
	}
	if( Sys_CheckParm( "-gcmap" ))
		GC_MemSample( "entity spawn" );
#endif
}

void SV_UnloadProgs( void )
{
	pending_cvar_t *pending_cvars_list;

	if( !svgame.hInstance )
		return;

	SV_DeactivateServer ();
	Delta_Shutdown ();
	/// TODO: reenable this when
	/// SV_UnloadProgs will be disabled
	//Mod_ClearUserData ();

	pending_cvars_list = Cvar_PrepareToUnlink( FCVAR_EXTDLL );

	if( svgame.dllFuncs2.pfnGameShutdown != NULL )
		svgame.dllFuncs2.pfnGameShutdown ();

	// now we can unload cvars
	Cvar_FullSet( "host_gameloaded", "0", FCVAR_READ_ONLY );

	// free entity baselines (GameCube SP may own BSS — never Z_Free those)
#if XASH_GAMECUBE
	if( gc_using_static_edicts )
	{
		gc_using_static_edicts = false;
		svs.static_entities = NULL;
		svs.baselines = NULL;
	}
	else
#endif
	{
		Z_Free( svs.static_entities );
		Z_Free( svs.baselines );
		svs.baselines = NULL;
	}

	// remove server cmds
	SV_KillOperatorCommands();

	// must unlink all game cvars,
	// before pointers on them will be lost...
	Cvar_UnlinkPendingCvars( pending_cvars_list );
	Cmd_Unlink( CMD_SERVERDLL );

	SV_FreeStringPool();

	Mod_ResetStudioAPI ();

	COM_FreeLibrary( svgame.hInstance );
	Mem_FreePool( &svgame.mempool );
	memset( &svgame, 0, sizeof( svgame ));
}

qboolean SV_LoadProgs( const char *name )
{
	int			version;
	static APIFUNCTION		GetEntityAPI;
	static APIFUNCTION2		GetEntityAPI2;
	static GIVEFNPTRSTODLL	GiveFnptrsToDll;
	static NEW_DLL_FUNCTIONS_FN	GiveNewDllFuncs;
	static enginefuncs_t	gpEngfuncs;
	static globalvars_t		gpGlobals;
	static playermove_t		gpMove;
	qboolean init_entity_api = false;

#if XASH_GAMECUBE
	{
		static qboolean lazy_cmd_added;

		if( !lazy_cmd_added )
		{
			lazy_cmd_added = true;
			Cmd_AddCommand( "gc_lazy_report", SV_GCLazyReport_f, "list the lazily spawned map logic entities (sv_gc_lazy_logic)" );
		}
	}
#endif

	if( svgame.hInstance )
		return true;

	// fill it in
	svgame.pmove = &gpMove;
	svgame.globals = &gpGlobals;
	svgame.mempool = Mem_AllocPool( "Server Edicts Zone" );

	svgame.hInstance = COM_LoadLibrary( name, true, false );
	if( !svgame.hInstance )
	{
		Mem_FreePool(&svgame.mempool);
		return false;
	}

	// make sure what new dll functions is cleared
	memset( &svgame.dllFuncs2, 0, sizeof( svgame.dllFuncs2 ));

	// make sure what physic functions is cleared
	memset( &svgame.physFuncs, 0, sizeof( svgame.physFuncs ));

	// revert fix for pfnPEntityOfEntIndex to be compatible with GoldSrc
	// games that rely on this bug
	if( FBitSet( host.bugcomp, BUGCOMP_PENTITYOFENTINDEX_FLAG ))
		gEngfuncs.pfnPEntityOfEntIndex = pfnPEntityOfEntIndexBroken;

	// make local copy of engfuncs to prevent overwrite it with bots.dll
	gpEngfuncs = gEngfuncs;

	GetEntityAPI = (APIFUNCTION)COM_GetProcAddress( svgame.hInstance, "GetEntityAPI" );
	GetEntityAPI2 = (APIFUNCTION2)COM_GetProcAddress( svgame.hInstance, "GetEntityAPI2" );
	GiveNewDllFuncs = (NEW_DLL_FUNCTIONS_FN)COM_GetProcAddress( svgame.hInstance, "GetNewDLLFunctions" );

	if( !GetEntityAPI && !GetEntityAPI2 )
	{
		COM_PushLibraryError( "missing GetEntityAPI and GetEntityAPI2 exports" );
		COM_FreeLibrary( svgame.hInstance );
		Con_Printf( S_ERROR "%s: failed to get address of GetEntityAPI proc\n", __func__ );
		svgame.hInstance = NULL;
		Mem_FreePool( &svgame.mempool );
		return false;
	}

	GiveFnptrsToDll = (GIVEFNPTRSTODLL)COM_GetProcAddress( svgame.hInstance, "GiveFnptrsToDll" );

	if( !GiveFnptrsToDll )
	{
		COM_PushLibraryError( "missing GiveFnptrsToDll export" );
		COM_FreeLibrary( svgame.hInstance );
		Con_Printf( S_ERROR "%s: failed to get address of GiveFnptrsToDll proc\n", __func__ );
		svgame.hInstance = NULL;
		Mem_FreePool( &svgame.mempool );
		return false;
	}

	GiveFnptrsToDll( &gpEngfuncs, svgame.globals );

	// get extended callbacks
	if( GiveNewDllFuncs )
	{
		version = NEW_DLL_FUNCTIONS_VERSION;

		if( !GiveNewDllFuncs( &svgame.dllFuncs2, &version ))
		{
			if( version != NEW_DLL_FUNCTIONS_VERSION )
				Con_Printf( S_WARN "%s: new interface version %i should be %i\n", __func__, NEW_DLL_FUNCTIONS_VERSION, version );
			memset( &svgame.dllFuncs2, 0, sizeof( svgame.dllFuncs2 ));
		}
	}

	version = INTERFACE_VERSION;

	if( GetEntityAPI2 && GetEntityAPI2( &svgame.dllFuncs, &version ))
	{
		if( INTERFACE_VERSION == version )
		{
			init_entity_api = true;
			Con_Reportf( "%s: ^2initailized extended EntityAPI ^7ver. %i\n", __func__, version );
		}
		else Con_Printf( S_WARN "%s: interface version %i should be %i\n", __func__, INTERFACE_VERSION, version );
	}

	if( !init_entity_api && GetEntityAPI && GetEntityAPI( &svgame.dllFuncs, version ))
	{
		init_entity_api = true;
		Con_Reportf( "%s: ^2initailized legacy EntityAPI ^7ver. %i\n", __func__, version );
	}

	if( !init_entity_api )
	{
		COM_PushLibraryError( "can't init entity API" );
		COM_FreeLibrary( svgame.hInstance );
		Con_Printf( S_ERROR "%s: couldn't get entity API\n", __func__ );
		svgame.hInstance = NULL;
		Mem_FreePool( &svgame.mempool );
		return false;
	}

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs operators begin\n" );
#endif
	SV_InitOperatorCommands();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs operators ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs studio api begin\n" );
#endif
	Mod_InitStudioAPI();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs studio api ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs physics api begin\n" );
#endif

	if( !SV_InitPhysicsAPI( ))
	{
		Con_Printf( S_WARN "%s: couldn't get physics API\n", __func__ );
	}
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs physics api ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs save restore begin\n" );
#endif

	// grab function SV_SaveGameComment
	SV_InitSaveRestore ();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs save restore ready\n" );
#endif

	svgame.globals->pStringBase = ""; // setup string base

	svgame.globals->maxEntities = GI->max_edicts;
	svgame.globals->maxClients = svs.maxclients;
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs edicts alloc begin\n" );
	gc_using_static_edicts = false;
	/* SP BSS when max_edicts fits the cap (valve gameinfo is typically
	 * 900–1200). Avoid tip Mem_Calloc of ~707 KiB (HW 20261106 map=NONE). */
	/* Menu and listen-server map loads may use the BSS pool whenever the
	 * edict table fits, including the retail default of 16 clients. */
	if( GI->max_edicts > 0 && GI->max_edicts <= GC_SP_EDICT_CAP
		&& ( svs.maxclients <= 1
			|| Sys_CheckParm( "-gclistenserver" )
			|| Sys_CheckParm( "-gcworldrender" )
			|| GC_MapLoadMemoryOpt() ) )
	{
		memset( gc_singleplayer_edicts, 0, sizeof( edict_t ) * (size_t)GI->max_edicts );
		memset( gc_singleplayer_baselines, 0, sizeof( entity_state_t ) * (size_t)GI->max_edicts );
		memset( gc_singleplayer_static_entities, 0, sizeof( gc_singleplayer_static_entities ));
		svgame.edicts = gc_singleplayer_edicts;
		svs.baselines = gc_singleplayer_baselines;
		svs.static_entities = gc_singleplayer_static_entities;
		gc_using_static_edicts = true;
		Con_Reportf( "Xash3D GameCube: SP BSS edicts max=%d clients=%d bytes=%s baselines=%s statics=%s\n",
			GI->max_edicts, svs.maxclients,
			Q_memprint( sizeof( edict_t ) * (size_t)GI->max_edicts ),
			Q_memprint( sizeof( entity_state_t ) * (size_t)GI->max_edicts ),
			Q_memprint( sizeof( gc_singleplayer_static_entities )));
	}
	else
#endif
	{
	svgame.edicts = Mem_Calloc( svgame.mempool, sizeof( edict_t ) * GI->max_edicts );
	svs.static_entities = Z_Calloc( sizeof( entity_state_t ) * MAX_STATIC_ENTITIES );
	svs.baselines = Z_Calloc( sizeof( entity_state_t ) * GI->max_edicts );
	}
	/* Soft-fail tip OOM (size>=48 KiB) can return NULL here; writing
	 * edicts[i].free then DSI's (DAR=0, Guru Meditation). */
	if( !svgame.edicts || !svs.static_entities || !svs.baselines )
	{
		Con_Printf( S_ERROR "%s: out of memory allocating edicts/baselines\n", __func__ );
		if( svgame.edicts )
		{
#if XASH_GAMECUBE
			if( !SV_IsStaticEdicts( svgame.edicts ))
#endif
			Mem_Free( svgame.edicts );
			svgame.edicts = NULL;
		}
		if( svs.static_entities )
		{
#if XASH_GAMECUBE
			if( !SV_IsStaticStaticEntities( svs.static_entities ))
#endif
			Z_Free( svs.static_entities );
			svs.static_entities = NULL;
		}
		if( svs.baselines )
		{
#if XASH_GAMECUBE
			if( !SV_IsStaticBaselines( svs.baselines ))
#endif
			Z_Free( svs.baselines );
			svs.baselines = NULL;
		}
#if XASH_GAMECUBE
		gc_using_static_edicts = false;
#endif
		COM_FreeLibrary( svgame.hInstance );
		svgame.hInstance = NULL;
		Mem_FreePool( &svgame.mempool );
		return false;
	}
	svgame.numEntities = svs.maxclients + 1; // clients + world

	for( int i = 0; i < GI->max_edicts; i++ )
		svgame.edicts[i].free = true; // mark all edicts as freed

	Cvar_FullSet( "host_gameloaded", "1", FCVAR_READ_ONLY );
	SV_AllocStringPool();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs edicts alloc ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs game description begin\n" );
#endif

	// fire once
	Con_Printf( "Dll loaded for game ^2\"%s\"\n", svgame.dllFuncs.pfnGetGameDescription( ));
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs game description ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs game init begin\n" );
#endif

	// all done, initialize game
	svgame.dllFuncs.pfnGameInit();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs game init ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs client move begin\n" );
#endif

	// initialize pm_shared
	SV_InitClientMove();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs client move ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs delta begin\n" );
#endif

	Delta_Init ();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs delta ready\n" );
	Con_Reportf( "Xash3D GameCube: server progs encoders begin\n" );
#endif

	// register custom encoders
	svgame.dllFuncs.pfnRegisterEncoders();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: server progs encoders ready\n" );
#endif

	return true;
}
