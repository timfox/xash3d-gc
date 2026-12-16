/*
s_load.c - sounds managment
Copyright (C) 2007 Uncle Mike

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
#include "client.h"
#include "sound.h"
#if XASH_GAMECUBE
#include "gamecube/mem_gamecube.h"
#include "filesystem.h"
#endif

// during registration it is possible to have more sounds
// than could actually be referenced during gameplay,
// because we don't want to free anything until we are
// sure we won't need it.
#if XASH_LOW_MEMORY == 2
// the reduced protocol caps sound precaches at MAX_SOUNDS (512); twice that
// leaves room for client-side and ambient names. 8192 entries were 512 KiB of
// MEM1 on GameCube for slots that are never filled. S_FindName returns NULL
// when the table is full, which callers already treat as a missing sound.
#define MAX_SFX      ( MAX_SOUNDS * 2 )
#else
#define MAX_SFX      8192
#endif
#define MAX_SFX_HASH (MAX_SFX/4)

static int      s_numSfx = 0;
static sfx_t    s_knownSfx[MAX_SFX];
static sfx_t    *s_sfxHashList[MAX_SFX_HASH];
static qboolean s_registering = false;
#if XASH_GAMECUBE
/* G118: under MapLoadMemoryOpt, allow small gameplay WAVs until this budget fills.
 * G121: per-file hard cap raised to 16 KiB (pl_gun3); Sound_LoadWAV matches. */
/* CapFaces listen stages tip-safe 11 kHz combat clips (~10 KiB each). Keep
 * several weapons + footsteps resident (ava listen was peak=0 with empty disc). */
#define GC_SFX_BUDGET_BYTES		(128u * 1024u)
/* G121: stock glock fire is pl_gun3.wav (~13 KiB PCM @ 22 kHz); lean DoD
 * shoots are truncated to ≤14 KiB so they clear the memopt WAV gate. */
#define GC_SFX_MAX_FILE_BYTES	(20u * 1024u)
/* Menu New Game runs the real map with its NPCs and tram: their sounds
 * (tram start/loop/brake ~90 KiB, footsteps, doors) thrashed the lean budget,
 * reloading from disc on every step. ~300-470 KiB of heap stays free there. */
#define GC_SFX_MENU_BUDGET_BYTES	(320u * 1024u)
#define GC_SFX_MENU_MAX_FILE_BYTES	(48u * 1024u)
/* c0a0 reaches the active world with only ~40 KiB of free heap. A 128 KiB
 * floor silently refused even 2–3 KiB footsteps and NPC one-shots. Keep a
 * real 16 KiB reserve for transient server/client work while admitting small
 * gameplay sounds; the byte budget and per-file cap still bound total usage. */
#define GC_SFX_MENU_HEAP_FLOOR	(16u * 1024u)
#define GC_SFX_BUDGET		( GC_MenuRunsServer() ? GC_SFX_MENU_BUDGET_BYTES : GC_SFX_BUDGET_BYTES )
#define GC_SFX_MAX_FILE		( GC_MenuRunsServer() ? GC_SFX_MENU_MAX_FILE_BYTES : GC_SFX_MAX_FILE_BYTES )
/* The ARAM sound store and the rule that a match never drops a sound were
 * tied to the menu route (GC_MenuRunsServer), which a DoD match is not: its
 * rifles (garand_shoot.wav, 122 KiB), explosions and ricochets asked the
 * 192 KiB file pool for one buffer, were refused and stayed silent.  A DoD
 * match takes the same paths; its MEM1 budget and per-file cap stay the lean
 * ones above, so anything larger than 20 KiB plays from ARAM. */
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
#define S_GCMatchSounds()	( true )
#else
#define S_GCMatchSounds()	GC_MenuRunsServer()
#endif
/* G124: gentle reclaim for small footsteps; hard retry drops one fire WAV. */
#define GC_SFX_LOAD_HEADROOM_SOFT	(4u * 1024u)
#define GC_SFX_LOAD_HEADROOM_HARD	(8u * 1024u)
#define GC_SFX_LRU_SLOTS		32
#define GC_SOUND_RUNTIME_BUDGETED	BIT( 2 )
static int      s_gcmapSoundSkips = 0;
static size_t   s_gc_sfx_budget_used;
static struct
{
	sfx_t *sfx;
	uint   stamp;
} s_gc_lru[GC_SFX_LRU_SLOTS];
static uint     s_gc_sfx_lru_clock;
/* Menu route: no disc reload of a sound before this time (host.realtime in
 * 1/10 s). A sound evicted or refused moments ago would otherwise be read
 * from disc again mid-frame on its next play: on c0a0d the wading and tram
 * sounds reloaded 558 times (27 ms/frame in packet parsing). */
static uint32_t s_gc_sfx_cooldown[MAX_SFX];
#define GC_SFX_EVICT_COOLDOWN	20	/* 2 s */
#define GC_SFX_REFUSE_COOLDOWN	100	/* 10 s */
static unsigned s_gc_snd_restores;

static qboolean S_GCIsGamedirSound( const char *name )
{
	size_t len = Q_strlen( GI->gamefolder );

	return len && Q_stricmp( GI->gamefolder, "valve" )
		&& !Q_strnicmp( name, GI->gamefolder, len ) && name[len] == '/';
}

static void S_GCSfxCooldown( const sfx_t *sfx, uint32_t tenths )
{
	if( S_GCMatchSounds() && sfx )
		s_gc_sfx_cooldown[sfx - s_knownSfx] = (uint32_t)( host.realtime * 10.0 ) + tenths;
}

static qboolean S_GCAllowRuntimeSoundLoad( void )
{
	if( !GC_MapLoadMemoryOpt() )
		return false;

	/* Keep map/bootstrap lean; once the client is active, admit bounded sounds
	 * from the dedicated SFX pool even when the map-load session is retained.
	 * The former menu-only heap floor rejected every ambient/NPC sound because
	 * the retained map arena made free-heap fluctuate below 128 KiB. */
	return cls.state == ca_active && !s_registering
		&& s_gc_sfx_budget_used < GC_SFX_BUDGET;
}

static qboolean S_GCSfxIsPlaying( const sfx_t *sfx )
{
	int ch;

	for( ch = 0; ch < snd.max_channels; ch++ )
	{
		if( snd.channels[ch].sfx == sfx )
			return true;
	}
	return false;
}

static void S_GCTouchBudgetedLru( sfx_t *sfx )
{
	int i;
	int free_slot = -1;

	if( !sfx )
		return;

	for( i = 0; i < GC_SFX_LRU_SLOTS; i++ )
	{
		if( s_gc_lru[i].sfx == sfx )
		{
			s_gc_lru[i].stamp = ++s_gc_sfx_lru_clock;
			return;
		}
		if( free_slot < 0 && !s_gc_lru[i].sfx )
			free_slot = i;
	}

	if( free_slot < 0 )
		free_slot = 0; /* rare: overwrite oldest slot metadata only */
	s_gc_lru[free_slot].sfx = sfx;
	s_gc_lru[free_slot].stamp = ++s_gc_sfx_lru_clock;
}

static void S_GCClearLruSlot( const sfx_t *sfx )
{
	int i;

	for( i = 0; i < GC_SFX_LRU_SLOTS; i++ )
	{
		if( s_gc_lru[i].sfx == sfx )
		{
			s_gc_lru[i].sfx = NULL;
			s_gc_lru[i].stamp = 0;
			return;
		}
	}
}

/*
===========
S_GCEvictBudgetedSfx

Drop one budgeted cache entry and clear channels that reference it.
===========
*/
static void S_GCEvictBudgetedSfx( sfx_t *sfx )
{
	int ch;

	if( !sfx || !sfx->cache || !FBitSet( sfx->cache->flags, GC_SOUND_RUNTIME_BUDGETED ))
		return;

	Con_Reportf( "Xash3D GameCube: G124 LRU evict sfx %s bytes=%u restores=%u\n",
		sfx->name, (uint)sfx->cache->size, s_gc_snd_restores );
	for( ch = 0; ch < snd.max_channels; ch++ )
	{
		if( snd.channels[ch].sfx == sfx )
			snd.channels[ch].sfx = NULL;
	}
	S_GCClearLruSlot( sfx );
	S_GCSfxCooldown( sfx, GC_SFX_EVICT_COOLDOWN );
	/* Drop the samples only: freeing the slot let the next new sound take
	 * its handle while the client's sound_index still pointed at it (an NPC
	 * footstep then replayed the announcer). The name stays, so the sound
	 * reloads on its next use. */
	if( sfx->cache->size > s_gc_sfx_budget_used )
		s_gc_sfx_budget_used = 0;
	else s_gc_sfx_budget_used -= sfx->cache->size;
	FS_FreeSound( sfx->cache );
	sfx->cache = NULL;
}

/*
===========
S_GCMakeRoomForBudgetedLoad

G124: reclaim MEM1 from least-recent non-playing budgeted SFX.
Soft path only drops small one-shots (≤ max_victim); hard retry may drop a
retained in-place fire WAV after a failed load.
===========
*/
static size_t S_GCMakeRoomForBudgetedLoad( const sfx_t *keep, size_t want, size_t max_victim )
{
	size_t freed = 0;

	if( want == 0 )
		want = GC_SFX_LOAD_HEADROOM_SOFT;
	/* Menu route: evict only when the budget is actually short, not before
	 * every load (two footsteps evicted each other on every step). */
	if( S_GCMatchSounds())
	{
		if( s_gc_sfx_budget_used + want <= GC_SFX_BUDGET )
			return 0;
		want = s_gc_sfx_budget_used + want - GC_SFX_BUDGET;
	}

	while( freed < want )
	{
		sfx_t *victim = NULL;
		uint victim_lru = ~0u;
		uint i;

		for( i = 0; i < s_numSfx; i++ )
		{
			sfx_t *sfx = &s_knownSfx[i];
			uint stamp = 0;
			int slot;

			if( sfx == keep || !sfx->name[0] || !sfx->cache )
				continue;
			if( !FBitSet( sfx->cache->flags, GC_SOUND_RUNTIME_BUDGETED ))
				continue;
			if( S_GCSfxIsPlaying( sfx ))
				continue;
			/* G125/G126: pin preloaded fire, footsteps, and ricochet — eviction
			 * then reload fails FS Find under MEM1 freelist pressure. */
			if( !Q_strnicmp( sfx->name, "player/pl_step", 14 )
				|| !Q_stricmp( sfx->name, "weapons/pl_gun3.wav" )
				|| !Q_strnicmp( sfx->name, "weapons/ric", 11 ))
				continue;
			/* A game's own sound/<gamedir>/ folder is pinned too: those are
			 * its working set, bounded by the budget and the per-file cap.
			 * Evicted, every reload is a disc read (~140 ms in Dolphin) — a
			 * jetski switching engine-loop bands thrashed its own loops. */
			if( S_GCIsGamedirSound( sfx->name ))
				continue;
			if( max_victim && sfx->cache->size > max_victim )
				continue;

			for( slot = 0; slot < GC_SFX_LRU_SLOTS; slot++ )
			{
				if( s_gc_lru[slot].sfx == sfx )
				{
					stamp = s_gc_lru[slot].stamp;
					break;
				}
			}
			if( stamp > victim_lru )
				continue;
			victim_lru = stamp;
			victim = sfx;
		}

		if( !victim )
			break;

		freed += victim->cache->size;
		S_GCEvictBudgetedSfx( victim );
	}

	return freed;
}
#endif

#if XASH_GAMECUBE
/*
ARAM keeps every sound that has been loaded, ready to play, so the MEM1 budget
is only a window: an evicted sound comes back by DMA, with no disc read and no
file buffer. The store is a ring, new sounds overwrite the oldest.
*/
#define GC_SND_ARAM_BYTES   ( 2u * 1024u * 1024u )
#define GC_SND_ARAM_ENTRIES 256

typedef struct
{
	uint32_t hash, aram, bytes;
} gc_snd_stored_t;

static gc_snd_stored_t s_gc_snd_store[GC_SND_ARAM_ENTRIES];
static uint32_t s_gc_snd_base, s_gc_snd_head, s_gc_snd_next;
static uint32_t s_gc_snd_bytes;

/* Claim the store on first use.  A DoD map has already given most of ARAM
 * to the world, textures and props by then (charlie: largest hole 1.2 MiB),
 * so take the largest ring that fits rather than none. */
static qboolean S_GCSoundStoreReady( void )
{
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* Claimed at sound init, before the map's streams.  A 2 MiB ring there
	 * cost charlie its 1.9 MiB light-face stream; 1 MiB leaves every stream
	 * what it had. */
	static const uint32_t sizes[] = { GC_SND_ARAM_BYTES / 2, GC_SND_ARAM_BYTES / 4, GC_SND_ARAM_BYTES / 8 };
#else
	static const uint32_t sizes[] = { GC_SND_ARAM_BYTES, GC_SND_ARAM_BYTES / 2, GC_SND_ARAM_BYTES / 4 };
#endif
	static uint32_t retry_at;

	if( s_gc_snd_base )
		return true;
	if( (uint32_t)( host.realtime * 10.0 ) < retry_at )
		return false;
	for( size_t i = 0; i < ARRAYSIZE( sizes ); i++ )
	{
		s_gc_snd_base = GC_AramReserveTagged( sizes[i], "sfx" );
		if( s_gc_snd_base )
		{
			s_gc_snd_bytes = sizes[i];
			Con_Reportf( "Xash3D GameCube: ARAM sound store %u KiB\n", (uint)( sizes[i] / 1024u ));
			return true;
		}
	}
	retry_at = (uint32_t)( host.realtime * 10.0 ) + 100;
	Con_Reportf( "Xash3D GameCube: ARAM sound store refused, no %u KiB hole\n", (uint)( sizes[ARRAYSIZE( sizes ) - 1] / 1024u ));
	return false;
}

/* Sound init: ARAM is still empty.  Asked on the first shot instead, the
 * ring met a full segment table on charlie and was refused for the match. */
void S_GCSoundStoreClaimEarly( void )
{
	(void)S_GCSoundStoreReady();
}

static uint32_t S_GCSoundHash( const char *name )
{
	uint32_t h = 2166136261u;

	for( ; *name; name++ )
		h = ( h ^ (byte)Q_tolower( *name )) * 16777619u;
	return h ? h : 1;
}

static const gc_snd_stored_t *S_GCSoundStored( const sfx_t *sfx )
{
	const uint32_t h = S_GCSoundHash( sfx->name );
	int i;

	for( i = 0; i < GC_SND_ARAM_ENTRIES; i++ )
	{
		if( s_gc_snd_store[i].hash == h )
			return &s_gc_snd_store[i];
	}
	return NULL;
}

static void S_GCDropAramBackedIn( uint32_t lo, uint32_t hi );

static void S_GCSoundStorePut( const sfx_t *sfx, wavdata_t *sc )
{
	const uint32_t bytes = (uint32_t)( sizeof( wavdata_t ) + sc->size );
	gc_snd_stored_t *e;
	int i;

	if( S_GCSoundStored( sfx ) || !S_GCSoundStoreReady() || bytes > s_gc_snd_bytes )
		return;
	if( s_gc_snd_head + bytes > s_gc_snd_bytes )
		s_gc_snd_head = 0;
	for( i = 0; i < GC_SND_ARAM_ENTRIES; i++ )
	{
		e = &s_gc_snd_store[i];
		if( e->hash && e->aram < s_gc_snd_head + bytes && e->aram + e->bytes > s_gc_snd_head )
			e->hash = 0;
	}
	S_GCDropAramBackedIn( s_gc_snd_head, s_gc_snd_head + bytes );
	e = &s_gc_snd_store[s_gc_snd_next];
	s_gc_snd_next = ( s_gc_snd_next + 1 ) % GC_SND_ARAM_ENTRIES;
	e->hash = S_GCSoundHash( sfx->name );
	e->aram = s_gc_snd_head;
	e->bytes = bytes;
	GC_AramCopy( s_gc_snd_base + e->aram, sc, bytes, true );
	s_gc_snd_head = ( s_gc_snd_head + bytes + 31u ) & ~31u;
}

/* Before a changelevel loads models: ARAM has the samples, and those file
 * buffers need the heap's big blocks more than idle sounds do. */
void S_GCReleaseIdleSounds( void )
{
	uint i;

	for( i = 0; i < s_numSfx; i++ )
	{
		sfx_t *sfx = &s_knownSfx[i];

		if( sfx->cache && S_GCSoundStored( sfx ) && !S_GCSfxIsPlaying( sfx ))
			S_GCEvictBudgetedSfx( sfx );
	}
}

/* Back into the budget from ARAM. NULL leaves it to the usual path. */
static wavdata_t *S_GCSoundFromStore( sfx_t *sfx )
{
	const gc_snd_stored_t *e = S_GCSoundStored( sfx );
	const size_t size = e ? e->bytes - sizeof( wavdata_t ) : 0;
	wavdata_t *sc;

	if( !e )
		return NULL;
	S_GCMakeRoomForBudgetedLoad( sfx, size, 0 );
	if( s_gc_sfx_budget_used + size > GC_SFX_BUDGET || GC_MemHeapFreeBytes() < GC_SFX_MENU_HEAP_FLOOR )
		return NULL;
	sc = Mem_TryMalloc( host.soundpool, e->bytes );
	if( !sc )
		return NULL;
	GC_AramCopy( s_gc_snd_base + e->aram, sc, e->bytes, false );
	s_gc_sfx_budget_used += size;
	S_GCTouchBudgetedLru( sfx );
	s_gc_snd_restores++;
	return sc;
}
#endif

#if XASH_GAMECUBE
/*
=================
ARAM-backed sounds

Retail plays every sound at full length whatever its size. MEM1 cannot hold
the large ones (tram start/brake, wading, long door moves, NPC speech), so
they are streamed from disc straight into the ARAM sound store in small
blocks, never as one file buffer, and the mixer DMAs only the span it is
about to read. MEM1 keeps a header with the ARAM address.
=================
*/
#define GC_SND_SPAN_BYTES 4096
#define GC_SND_STREAM_BLOCK 2048

const byte *S_GCWavSpan( const wavdata_t *wav, int first_frame, int *num_frames )
{
	static byte span[GC_SND_SPAN_BYTES] __attribute__(( aligned( 32 )));
	const int frame = Q_max( 1, wav->width * wav->channels );
	int count = *num_frames;

	if( count * frame > (int)sizeof( span ))
		count = (int)sizeof( span ) / frame;
	if( count > 0 )
		GC_AramCopy( S_GCWavAram( wav ) + (uint32_t)( first_frame * frame ), span,
			(uint)( count * frame ), false );
	*num_frames = count;
	return span;
}

/* Drop ARAM-backed sounds whose samples a ring write is about to reuse. */
static void S_GCDropAramBackedIn( uint32_t lo, uint32_t hi )
{
	uint i;
	int ch;

	for( i = 0; i < s_numSfx; i++ )
	{
		sfx_t *sfx = &s_knownSfx[i];
		uint32_t a;

		if( !sfx->cache || !FBitSet( sfx->cache->flags, GC_SOUND_ARAM_BACKED ))
			continue;
		a = S_GCWavAram( sfx->cache ) - s_gc_snd_base;
		if( a >= hi || a + sfx->cache->size <= lo )
			continue;
		for( ch = 0; ch < snd.max_channels; ch++ )
		{
			if( snd.channels[ch].sfx == sfx )
				snd.channels[ch].sfx = NULL;
		}
		FS_FreeSound( sfx->cache );
		sfx->cache = NULL;
	}
}

static wavdata_t *S_GCAramBackedHeader( const wavdata_t *hdr, uint32_t pcm_aram )
{
	wavdata_t *sc = Mem_TryMalloc( host.soundpool, sizeof( wavdata_t ) + sizeof( uint32_t ));

	if( !sc )
		return NULL;
	*sc = *hdr;
	sc->flags = ( hdr->flags & SOUND_LOOPED ) | GC_SOUND_ARAM_BACKED;
	memcpy( sc->buffer, &pcm_aram, sizeof( pcm_aram ));
	return sc;
}

static uint32_t S_GCFileLong( const byte *p )
{
	return (uint32_t)p[0] | ( (uint32_t)p[1] << 8 ) | ( (uint32_t)p[2] << 16 ) | ( (uint32_t)p[3] << 24 );
}

/* Same header rules as Sound_LoadWAV (PCM only), read chunk by chunk. */
static wavdata_t *S_GCStreamSoundToAram( sfx_t *sfx )
{
	const char *name = sfx->name[0] == '*' ? sfx->name + 1 : sfx->name;
	const gc_snd_stored_t *stored = S_GCSoundStored( sfx );
	wavdata_t hdr;
	byte buf[GC_SND_STREAM_BLOCK] __attribute__(( aligned( 32 )));
	byte chunk[32];
	fs_offset_t data_ofs = -1, pos;
	uint32_t data_len = 0, mark_samples = 0, bytes, done;
	qboolean have_fmt = false, have_cue = false;
	file_t *f;
	gc_snd_stored_t *e;
	int i;

	/* Already in ARAM from an earlier load: only the header comes back. */
	if( stored && stored->bytes > sizeof( wavdata_t ))
	{
		GC_AramCopy( s_gc_snd_base + stored->aram, &hdr, sizeof( hdr ), false );
		if( hdr.size == stored->bytes - sizeof( wavdata_t ))
			return S_GCAramBackedHeader( &hdr, s_gc_snd_base + stored->aram + sizeof( wavdata_t ));
	}
	if( !S_GCSoundStoreReady( ))
		return NULL;

	/* Sentence words name the file without its extension. */
	f = FS_Open( va( "sound/%s%s", name, COM_FileExtension( name )[0] ? "" : ".wav" ), "rb", false );
	if( !f )
	{
		Con_Reportf( S_WARN "Xash3D GameCube: sound %s not found for ARAM\n", sfx->name );
		return NULL;
	}
	memset( &hdr, 0, sizeof( hdr ));
	if( FS_Read( f, chunk, 12 ) != 12 || memcmp( chunk, "RIFF", 4 ) || memcmp( chunk + 8, "WAVE", 4 ))
		goto fail;
	for( pos = 12; FS_Seek( f, pos, SEEK_SET ) == 0 && FS_Read( f, chunk, 8 ) == 8; )
	{
		const uint32_t len = S_GCFileLong( chunk + 4 );
		const fs_offset_t body = pos + 8;

		if( !memcmp( chunk, "fmt ", 4 ) && len >= 16 && FS_Read( f, buf, 16 ) == 16 )
		{
			if( buf[0] != 1 || buf[1] != 0 ) // PCM only; mp3-in-wav stays on the file path
				goto fail;
			hdr.channels = buf[2];
			hdr.rate = (word)S_GCFileLong( buf + 4 );
			hdr.width = ( buf[14] | ( buf[15] << 8 )) / 8;
			have_fmt = true;
		}
		else if( !memcmp( chunk, "cue ", 4 ) && len >= 28 && FS_Read( f, buf, 28 ) == 28 )
		{
			hdr.loop_start = S_GCFileLong( buf + 24 );
			SetBits( hdr.flags, SOUND_LOOPED );
			have_cue = true;
		}
		else if( !memcmp( chunk, "LIST", 4 ) && have_cue && !mark_samples && len >= 24
			&& FS_Read( f, buf, 24 ) == 24 && !memcmp( buf + 20, "mark", 4 ))
		{
			mark_samples = hdr.loop_start + S_GCFileLong( buf + 16 );
		}
		else if( !memcmp( chunk, "data", 4 ))
		{
			data_ofs = body;
			data_len = len;
		}
		pos = body + (( len + 1 ) & ~1u );
	}
	if( !have_fmt || data_ofs < 0 || ( hdr.channels != 1 && hdr.channels != 2 )
		|| ( hdr.width != 1 && hdr.width != 2 ))
		goto fail;

	hdr.samples = data_len / hdr.width;
	if( mark_samples )
	{
		if( hdr.samples < mark_samples )
			goto fail;
		hdr.samples = mark_samples;
	}
	hdr.samples /= hdr.channels;
	if( !hdr.samples )
		goto fail;
	if( FBitSet( hdr.flags, SOUND_LOOPED ) && hdr.loop_start >= hdr.samples )
	{
		ClearBits( hdr.flags, SOUND_LOOPED );
		hdr.loop_start = 0;
	}
	hdr.type = WF_PCMDATA;
	hdr.size = hdr.samples * hdr.width * hdr.channels;
	bytes = (uint32_t)( sizeof( wavdata_t ) + hdr.size );
	if( bytes > s_gc_snd_bytes / 2 )
		goto fail;

	/* Claim ring space the way S_GCSoundStorePut does. */
	if( s_gc_snd_head + bytes > s_gc_snd_bytes )
		s_gc_snd_head = 0;
	for( i = 0; i < GC_SND_ARAM_ENTRIES; i++ )
	{
		e = &s_gc_snd_store[i];
		if( e->hash && e->aram < s_gc_snd_head + bytes && e->aram + e->bytes > s_gc_snd_head )
			e->hash = 0;
	}
	S_GCDropAramBackedIn( s_gc_snd_head, s_gc_snd_head + bytes );

	FS_Seek( f, data_ofs, SEEK_SET );
	for( done = 0; done < hdr.size; )
	{
		const uint32_t n = Q_min( (uint32_t)sizeof( buf ), hdr.size - done );
		uint32_t k;

		if( FS_Read( f, buf, n ) != (fs_offset_t)n )
			goto fail;
		if( hdr.width == 2 )
		{
			for( k = 0; k + 1 < n; k += 2 )
			{
				const short v = (short)( buf[k] | ( buf[k + 1] << 8 ));
				memcpy( buf + k, &v, sizeof( v ));
			}
		}
		else
		{
			for( k = 0; k < n; k++ )
				buf[k] = (byte)((int)buf[k] - 128 );
		}
		GC_AramCopy( s_gc_snd_base + s_gc_snd_head + sizeof( wavdata_t ) + done, buf, n, true );
		done += n;
	}
	FS_Close( f );
	f = NULL;
	/* Marked in the ARAM copy so the next play skips the MEM1 attempt. */
	SetBits( hdr.flags, GC_SOUND_ARAM_BACKED );
	GC_AramCopy( s_gc_snd_base + s_gc_snd_head, &hdr, sizeof( hdr ), true );
	ClearBits( hdr.flags, GC_SOUND_ARAM_BACKED );

	e = &s_gc_snd_store[s_gc_snd_next];
	s_gc_snd_next = ( s_gc_snd_next + 1 ) % GC_SND_ARAM_ENTRIES;
	e->hash = S_GCSoundHash( sfx->name );
	e->aram = s_gc_snd_head;
	e->bytes = bytes;
	s_gc_snd_head = ( s_gc_snd_head + bytes + 31u ) & ~31u;
	Con_Reportf( "Xash3D GameCube: sound %s streamed to ARAM (%s)\n", sfx->name, Q_memprint( hdr.size ));
	return S_GCAramBackedHeader( &hdr, s_gc_snd_base + e->aram + sizeof( wavdata_t ));

fail:
	if( f )
		FS_Close( f );
	Con_Reportf( S_WARN "Xash3D GameCube: sound %s could not stream to ARAM\n", sfx->name );
	return NULL;
}
#endif

#define SENTENCE_INDEX -99999 // unique sentence index
static string   s_sentenceImmediateName;	// keep dummy sentence name

#if XASH_GAMECUBE
/*
===========
S_AllowNextGameplaySoundLoad / S_DisallowGameplaySoundLoad

G91 legacy hooks. G118 uses a cumulative byte budget for gameplay loads, so
these are no-ops kept for call-site compatibility.
===========
*/
void S_AllowNextGameplaySoundLoad( void )
{
}

void S_DisallowGameplaySoundLoad( void )
{
}

size_t S_GCGameplaySfxBudgetUsed( void )
{
	return s_gc_sfx_budget_used;
}
#endif

/*
=================
S_SoundList_f
=================
*/
void S_SoundList_f( void )
{
	sfx_t	*sfx;
	int	i, totalSfx = 0;
	int	totalSize = 0;

	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] )
			continue;

		wavdata_t *sc = sfx->cache;
		if( sc )
		{
			totalSize += sc->size;

			if( FBitSet( sc->flags, SOUND_LOOPED ))
				Con_Printf( "L" );
			else
				Con_Printf( " " );

			if( sfx->name[0] == '*' || !Q_strncmp( sfx->name, DEFAULT_SOUNDPATH, sizeof( DEFAULT_SOUNDPATH ) - 1 ))
				Con_Printf( " (%2db) %s : %s\n", sc->width * 8, Q_memprint( sc->size ), sfx->name );
			else Con_Printf( " (%2db) %s : " DEFAULT_SOUNDPATH "%s\n", sc->width * 8, Q_memprint( sc->size ), sfx->name );
			totalSfx++;
		}
	}

	Con_Printf( "-------------------------------------------\n" );
	Con_Printf( "%i total sounds\n", totalSfx );
	Con_Printf( "%s total memory\n", Q_memprint( totalSize ));
	Con_Printf( "\n" );
}

/*
=================
S_CreateDefaultSound
=================
*/
static wavdata_t *S_CreateDefaultSound( void )
{
	uint samples = SOUND_DMA_SPEED;
	uint channels = 1;
	uint width = 2;
#if XASH_GAMECUBE
	/* The default entry is only a silent fallback sample.  It is never a
	 * streamed/gameplay asset, so a full-second buffer wastes 96 KiB of MEM1
	 * before the retail menu or a map has even started. */
	qboolean tinyFallback = true;
#endif
	size_t size = samples * width * channels;

#if XASH_GAMECUBE
	if( tinyFallback )
	{
		samples = 512;
		size = samples * width * channels;
	}
#endif

	wavdata_t *sc = Mem_Calloc( sndpool, sizeof( wavdata_t ) + size );

#if XASH_GAMECUBE
	if( !sc && tinyFallback )
	{
		/* Under the retail menu memory ceiling even a 512-sample silent
		 * fallback may not fit. Keep a much smaller silence block instead of
		 * dereferencing a failed pool allocation. */
		samples = 64;
		size = samples * width * channels;
		sc = Mem_Calloc( sndpool, sizeof( wavdata_t ) + size );
		if( sc )
			Con_Reportf( "Xash3D GameCube: default sound fallback reduced samples=%u bytes=%u\n",
				samples, (uint)size );
	}
#endif

	if( !sc )
	{
		Con_Reportf( "Xash3D: default sound allocation failed\n" );
		return NULL;
	}

	sc->width = width;
	sc->channels = channels;
	sc->rate = SOUND_DMA_SPEED;
	sc->samples = samples;
	sc->size = size;

#if XASH_GAMECUBE
	if( tinyFallback )
	{
		sc->rate = SOUND_11k;
		Con_Reportf( "Xash3D GameCube: tiny default sound fallback samples=%u bytes=%u\n",
			samples, (uint)size );
	}
#endif

	return sc;
}

/*
=================
S_LoadSound
=================
*/
wavdata_t *S_LoadSound( sfx_t *sfx )
{
	wavdata_t	*sc = NULL;

	if( !sfx ) return NULL;

	// see if still in memory
	if( sfx->cache )
	{
#if XASH_GAMECUBE
		if( FBitSet( sfx->cache->flags, GC_SOUND_RUNTIME_BUDGETED ))
			S_GCTouchBudgetedLru( sfx );
#endif
		return sfx->cache;
	}

	if( COM_StringEmptyOrNULL( sfx->name ))
		return NULL;

#if XASH_GAMECUBE
	/* Optional menu/gameplay sounds can trigger filesystem path allocations.
	 * Once MEM1 is nearly full, the bundled ISO9660 layer cannot safely probe
	 * those paths; let the mixer drop the sound instead of entering it. */
	if( GC_MemHeapFreeBytes() < 4096 && Q_stricmp( sfx->name, "*default" ))
	{
		static qboolean logged_lowmem_sound_skip;
		if( !logged_lowmem_sound_skip )
		{
			logged_lowmem_sound_skip = true;
			Con_Reportf( "Xash3D GameCube: optional sound loads skipped below 4 KiB MEM1\n" );
		}
		return NULL;
	}

	/* Announcer lines are streamed (S_GCStreamVoice), never cached. */
	if( GC_MenuRunsServer() && !Q_strnicmp( sfx->name, "tride/", 6 ))
		return NULL;
	/* Streamed to ARAM before (sentence words are freed after each
	 * sentence): take the header again, no disc read or MEM1 attempt. */
	if( S_GCMatchSounds() && s_gc_snd_base && Q_stricmp( sfx->name, "*default" ))
	{
		const gc_snd_stored_t *e = S_GCSoundStored( sfx );
		wavdata_t hdr;

		if( e && e->bytes > sizeof( wavdata_t ))
		{
			GC_AramCopy( s_gc_snd_base + e->aram, &hdr, sizeof( hdr ), false );
			if( FBitSet( hdr.flags, GC_SOUND_ARAM_BACKED ) && hdr.size == e->bytes - sizeof( wavdata_t ))
				return ( sfx->cache = S_GCAramBackedHeader( &hdr, s_gc_snd_base + e->aram + sizeof( wavdata_t )));
		}
	}
	/* Larger than a MEM1 sound may be: play it from ARAM at full length. */
	if( S_GCMatchSounds() && Q_stricmp( sfx->name, "*default" )
		&& FS_FileSize( va( "sound/%s%s", sfx->name[0] == '*' ? sfx->name + 1 : sfx->name,
			COM_FileExtension( sfx->name )[0] ? "" : ".wav" ), false ) > GC_SFX_MAX_FILE + 1024 )
	{
		if( (uint32_t)( host.realtime * 10.0 ) < s_gc_sfx_cooldown[sfx - s_knownSfx] )
			return NULL;
		sfx->cache = S_GCStreamSoundToAram( sfx );
		if( !sfx->cache )
			S_GCSfxCooldown( sfx, GC_SFX_REFUSE_COOLDOWN );
		return sfx->cache;
	}
	if( GC_MapLoadMemoryOpt() && Q_stricmp( sfx->name, "*default" )
		&& !S_GCAllowRuntimeSoundLoad() )
	{
		/* In a match with the MEM1 budget full, retail would still play
		 * it: take it from the ARAM store (or stream it there) rather than
		 * drop it. Registration and map load stay lean. */
		if( S_GCMatchSounds() && cls.state == ca_active && !s_registering )
		{
			if(( sfx->cache = S_GCSoundFromStore( sfx )) != NULL )
				return sfx->cache;
			if( (uint32_t)( host.realtime * 10.0 ) < s_gc_sfx_cooldown[sfx - s_knownSfx] )
				return NULL;
			sfx->cache = S_GCStreamSoundToAram( sfx );
			if( !sfx->cache )
				S_GCSfxCooldown( sfx, GC_SFX_REFUSE_COOLDOWN );
			else if( s_gcmapSoundSkips++ < 8 )
				Con_Reportf( "Xash3D GameCube: sound budget full, %s plays from ARAM\n", sfx->name );
			return sfx->cache;
		}
		if( s_gcmapSoundSkips < 8 )
			Con_Reportf( "Xash3D GameCube: sound load skipped for map-load memopt %s\n", sfx->name );
		s_gcmapSoundSkips++;
		return NULL;
	}
	if( S_GCMatchSounds() && Q_stricmp( sfx->name, "*default" ))
	{
		if(( sfx->cache = S_GCSoundFromStore( sfx )) != NULL )
			return sfx->cache;
		if( (uint32_t)( host.realtime * 10.0 ) < s_gc_sfx_cooldown[sfx - s_knownSfx] )
			return NULL;
		/* Too big for the budget: don't take a file buffer just to refuse it. */
		if( FS_FileSize( va( "sound/%s", sfx->name[0] == '*' ? sfx->name + 1 : sfx->name ), false ) > GC_SFX_MAX_FILE + 1024 )
		{
			S_GCSfxCooldown( sfx, GC_SFX_REFUSE_COOLDOWN );
			Con_Reportf( "Xash3D GameCube: sound over the file limit %s\n", sfx->name );
			return NULL;
		}
	}
	if( S_GCAllowRuntimeSoundLoad() )
	{
		/* Drop finished button10 only; do not rotate other pl_step* here —
		 * preload needs all four resident, and soft eviction was discarding
		 * them one-by-one before the next RegisterSound. */
		if( !Q_strnicmp( sfx->name, "player/pl_step", 14 ))
		{
			uint i;
			for( i = 0; i < s_numSfx; i++ )
			{
				sfx_t *other = &s_knownSfx[i];
				if( other->cache && !Q_stricmp( other->name, "buttons/button10.wav" ))
					S_GCEvictBudgetedSfx( other );
			}
		}
		else
		{
			/* G125: weapon fire needs a ~13 KiB FS file buffer — reclaim every
			 * small budgeted SFX (preloaded steps) before the first attempt. */
			size_t want = GC_SFX_LOAD_HEADROOM_SOFT;
			if( !Q_strnicmp( sfx->name, "weapons/", 8 ))
				want = 16u * 1024u;
			{
				size_t reclaimed = S_GCMakeRoomForBudgetedLoad( sfx, want, 8u * 1024u );
				if( reclaimed )
					Con_Reportf( "Xash3D GameCube: G125 LRU reclaimed=%u before %s\n",
						(uint)reclaimed, sfx->name );
			}
		}
		Con_Reportf( "Xash3D GameCube: sound load allowed for gameplay sfx %s\n", sfx->name );
	}
#endif

	// load it from disk
	if( Q_stricmp( sfx->name, "*default" ))
	{
		// load it from disk
		if( s_warn_late_precache.value > 0 && cls.state == ca_active )
			Con_Printf( S_WARN "%s: late precache of %s\n", __func__, sfx->name );

		if( sfx->name[0] == '*' )
			sc = FS_LoadSound( sfx->name + 1, NULL, 0 );
		else
			sc = FS_LoadSound( sfx->name, NULL, 0 );
	}

	if( !sc )
	{
#if XASH_GAMECUBE
		if( GC_MapLoadMemoryOpt() && Q_stricmp( sfx->name, "*default" )
			&& S_GCAllowRuntimeSoundLoad() )
		{
			size_t reclaimed = S_GCMakeRoomForBudgetedLoad( sfx, 16u * 1024u, 8u * 1024u );
			FS_ClearFindMissCache();
			if( reclaimed )
				Con_Reportf( "Xash3D GameCube: G125 LRU retry reclaimed=%u for %s\n",
					(uint)reclaimed, sfx->name );
			if( sfx->name[0] == '*' )
				sc = FS_LoadSound( sfx->name + 1, NULL, 0 );
			else
				sc = FS_LoadSound( sfx->name, NULL, 0 );
			if( sc )
				Con_Reportf( "Xash3D GameCube: G125 load retry ok for %s\n", sfx->name );
		}
		/* No MEM1 block for the file buffer (ttrain_start1 needs 29 KiB on
		 * a fragmented heap): the ARAM path reads it in 2 KiB blocks. */
		if( !sc && S_GCMatchSounds() && Q_stricmp( sfx->name, "*default" )
			&& ( sfx->cache = S_GCStreamSoundToAram( sfx )) != NULL )
			return sfx->cache;
		if( !sc && GC_MapLoadMemoryOpt() && Q_stricmp( sfx->name, "*default" ))
		{
			S_GCSfxCooldown( sfx, GC_SFX_REFUSE_COOLDOWN );
			Con_Reportf( "Xash3D GameCube: sound fallback skipped for map-load memopt %s\n", sfx->name );
			return NULL;
		}
#endif
		if( !sc )
			sc = S_CreateDefaultSound();
	}

	if( !sc )
		return NULL;

	if( sc->rate < SOUND_11k ) // some bad sounds
		Sound_Process( &sc, SOUND_11k, sc->width, sc->channels, SOUND_RESAMPLE );
	else if( sc->rate > SOUND_11k && sc->rate < SOUND_22k ) // some bad sounds
		Sound_Process( &sc, SOUND_22k, sc->width, sc->channels, SOUND_RESAMPLE );
	else if( sc->rate > SOUND_22k && sc->rate != SOUND_44k ) // some bad sounds
		Sound_Process( &sc, SOUND_44k, sc->width, sc->channels, SOUND_RESAMPLE );

#if XASH_GAMECUBE
	if( GC_MapLoadMemoryOpt() && Q_stricmp( sfx->name, "*default" ))
	{
		int peak = 0;

		/* Only now is the size known: the room made before the load was a guess. */
		if( S_GCMatchSounds() && sc->size <= GC_SFX_MAX_FILE )
			S_GCMakeRoomForBudgetedLoad( sfx, sc->size, 0 );

		if( sc->size > GC_SFX_MAX_FILE
			|| s_gc_sfx_budget_used + sc->size > GC_SFX_BUDGET
			|| ( S_GCMatchSounds() && GC_MemHeapFreeBytes() < GC_SFX_MENU_HEAP_FLOOR ))
		{
			S_GCSfxCooldown( sfx, GC_SFX_REFUSE_COOLDOWN );
			Con_Reportf( "Xash3D GameCube: gameplay sfx budget refused name=%s size=%u used=%u cap=%u\n",
				sfx->name, (uint)sc->size, (uint)s_gc_sfx_budget_used, (uint)GC_SFX_BUDGET );
			FS_FreeSound( sc );
			/* Out of MEM1 budget: still play it, from ARAM. */
			if( S_GCMatchSounds())
			{
				sfx->cache = S_GCStreamSoundToAram( sfx );
				if( sfx->cache )
					s_gc_sfx_cooldown[sfx - s_knownSfx] = 0;
				return sfx->cache;
			}
			return NULL;
		}

		s_gc_sfx_budget_used += sc->size;
		SetBits( sc->flags, GC_SOUND_RUNTIME_BUDGETED );
		S_GCTouchBudgetedLru( sfx );
		if( S_GCMatchSounds())
			S_GCSoundStorePut( sfx, sc );

		if( sc->width == 2 )
		{
			const int16_t *samples = (const int16_t *)sc->buffer;
			for( size_t i = 0; i < sc->size / sizeof( *samples ); i++ )
			{
				int value = samples[i];
				if( value < 0 ) value = -value;
				if( value > peak ) peak = value;
			}
		}
		else
		{
			for( size_t i = 0; i < sc->size; i++ )
			{
				int value = abs((signed char)sc->buffer[i] );
				if( value > peak ) peak = value;
			}
		}
		Con_Reportf( "Xash3D GameCube: gameplay sound decoded samples=%u bytes=%u rate=%u width=%u channels=%u peak=%d budget_used=%u cap=%u\n",
			sc->samples, (uint)sc->size, sc->rate, sc->width, sc->channels, peak,
			(uint)s_gc_sfx_budget_used, (uint)GC_SFX_BUDGET );
	}
#endif

	sfx->cache = sc;

	return sfx->cache;
}

/*
==================
S_FindName

==================
*/
sfx_t *S_FindName( const char *pname, qboolean *pfInCache )
{
	sfx_t	*sfx;
	uint	i;
	string	name;

	if( COM_StringEmptyOrNULL( pname ) || !snd.initialized )
		return NULL;

	if( Q_strlen( pname ) >= sizeof( sfx->name ))
		return NULL;

	Q_strncpy( name, pname, sizeof( name ));
	COM_FixSlashes( name );

	// see if already loaded
	uint hash = COM_HashKey( name, MAX_SFX_HASH );
	for( sfx = s_sfxHashList[hash]; sfx; sfx = sfx->hashNext )
	{
		if( !Q_strcmp( sfx->name, name ))
		{
			if( pfInCache )
			{
				// indicate whether or not sound is currently in the cache.
				*pfInCache = ( sfx->cache != NULL ) ? true : false;
			}
			// prolonge registration
			sfx->servercount = cl.servercount;
			return sfx;
		}
	}

	// find a free sfx slot spot
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++)
		if( !sfx->name[0] ) break; // free spot

	if( i == s_numSfx )
	{
		if( s_numSfx == MAX_SFX )
			return NULL;
		s_numSfx++;
	}

	sfx = &s_knownSfx[i];
	memset( sfx, 0, sizeof( *sfx ));
#if XASH_GAMECUBE
	s_gc_sfx_cooldown[i] = 0;
#endif
	if( pfInCache ) *pfInCache = false;
	Q_strncpy( sfx->name, name, sizeof( sfx->name ));
	sfx->servercount = cl.servercount;
	sfx->hashValue = COM_HashKey( sfx->name, MAX_SFX_HASH );

	// link it in
	sfx->hashNext = s_sfxHashList[sfx->hashValue];
	s_sfxHashList[sfx->hashValue] = sfx;

	return sfx;
}

/*
==================
S_FreeSound
==================
*/
void S_FreeSound( sfx_t *sfx )
{
	if( !sfx || !sfx->name[0] )
		return;

	// de-link it from the hash tree
	sfx_t **prev = &s_sfxHashList[sfx->hashValue];
	while( 1 )
	{
		sfx_t *hashSfx = *prev;
		if( !hashSfx )
			break;

		if( hashSfx == sfx )
		{
			*prev = hashSfx->hashNext;
			break;
		}
		prev = &hashSfx->hashNext;
	}

	if( clgame.soundFuncs.pfnS_FreeSound )
	{
#if XASH_GAMECUBE
		if( sfx->cache && FBitSet( sfx->cache->flags, GC_SOUND_RUNTIME_BUDGETED ))
		{
			if( sfx->cache->size > s_gc_sfx_budget_used )
				s_gc_sfx_budget_used = 0;
			else s_gc_sfx_budget_used -= sfx->cache->size;
		}
#endif
		clgame.soundFuncs.pfnS_FreeSound( sfx, sfx - s_knownSfx );
		return;
	}

#if XASH_GAMECUBE
	if( sfx->cache && FBitSet( sfx->cache->flags, GC_SOUND_RUNTIME_BUDGETED ))
	{
		if( sfx->cache->size > s_gc_sfx_budget_used )
			s_gc_sfx_budget_used = 0;
		else s_gc_sfx_budget_used -= sfx->cache->size;
	}
#endif
	if( sfx->cache )
		FS_FreeSound( sfx->cache );
	memset( sfx, 0, sizeof( *sfx ));
}

/*
=====================
S_BeginRegistration

=====================
*/
void S_BeginRegistration( void )
{
	snd.have_ambient_sfx = false;

	// check for automatic ambient sounds
	for( int i = 0; i < NUM_AMBIENTS; i++ )
	{
		if( !GI->ambientsound[i][0] )
			continue;	// empty slot

		snd.ambient_sfx[i] = S_RegisterSound( GI->ambientsound[i] );
		if( snd.ambient_sfx[i] )
			snd.have_ambient_sfx = true; // allow auto-ambients
	}

	s_registering = true;
}

/*
=====================
S_EndRegistration

=====================
*/
void S_EndRegistration( void )
{
	sfx_t	*sfx;
	int	i;

	if( !s_registering || !snd.initialized )
		return;

	// free any sounds not from this registration sequence
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] || !Q_stricmp( sfx->name, "*default" ))
			continue; // don't release default sound

		if( sfx->servercount != cl.servercount )
			S_FreeSound( sfx ); // don't need this sound
	}

	// load everything in
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
	{
		if( !sfx->name[0] )
			continue;
		S_LoadSound( sfx );
	}
	s_registering = false;
}

/*
==================
S_RegisterSound

==================
*/
sound_t S_RegisterSound( const char *name )
{
	sfx_t	*sfx;

	if( COM_StringEmptyOrNULL( name ) || !snd.initialized )
		return -1;

	if( S_TestSoundChar( name, '!' ))
	{
		Q_strncpy( s_sentenceImmediateName, name, sizeof( s_sentenceImmediateName ));
		return SENTENCE_INDEX;
	}

	// some stupid mappers used leading '/' or '\' in path to models or sounds
	if( name[0] == '/' || name[0] == '\\' ) name++;
	if( name[0] == '/' || name[0] == '\\' ) name++;

#if XASH_GAMECUBE
	/* G126: only ric1 is preloaded; alias ric2–5 so dynamic Find/FS never runs.
	 * A match (menu runs the server) has the ARAM sound store, so it plays
	 * all five ricochets as retail does. */
	if( GC_MapLoadMemoryOpt() && !S_GCMatchSounds()
		&& !Q_strnicmp( name, "weapons/ric", 11 )
		&& Q_stricmp( name, "weapons/ric1.wav" ))
		name = "weapons/ric1.wav";
#endif

	sfx = S_FindName( name, NULL );
	if( !sfx ) return -1;

	sfx->servercount = cl.servercount;
	if( !s_registering ) S_LoadSound( sfx );

	return sfx - s_knownSfx;
}

sfx_t *S_GetSfxByHandle( sound_t handle )
{
	if( !snd.initialized )
		return NULL;

	// create new sfx
	if( handle == SENTENCE_INDEX )
		return S_FindName( s_sentenceImmediateName, NULL );

	if( handle < 0 || handle >= s_numSfx )
		return NULL;

	return &s_knownSfx[handle];
}

/*
=================
S_InitSounds
=================
*/
void S_InitSounds( void )
{
#if XASH_GAMECUBE
	s_gc_sfx_budget_used = 0;
	s_gcmapSoundSkips = 0;
	s_gc_sfx_lru_clock = 0;
	memset( s_gc_lru, 0, sizeof( s_gc_lru ));
#endif
	// create unused 0-entry
	Q_strncpy( s_knownSfx->name, "*default", sizeof( s_knownSfx->name ));
	s_knownSfx->hashValue = COM_HashKey( s_knownSfx->name, MAX_SFX_HASH );
	s_knownSfx->hashNext = s_sfxHashList[s_knownSfx->hashValue];
	s_sfxHashList[s_knownSfx->hashValue] = s_knownSfx;
	s_knownSfx->cache = S_CreateDefaultSound();
	s_numSfx = 1;
}

/*
=================
S_FreeSounds
=================
*/
void S_FreeSounds( void )
{
	sfx_t	*sfx;
	int	i;

	if( !snd.initialized )
		return;

	// stop all sounds
	S_StopAllSounds( true );

	// free all sounds
	for( i = 0, sfx = s_knownSfx; i < s_numSfx; i++, sfx++ )
		S_FreeSound( sfx );


	memset( s_knownSfx, 0, sizeof( s_knownSfx ));
	memset( s_sfxHashList, 0, sizeof( s_sfxHashList ));

	s_numSfx = 0;
}
