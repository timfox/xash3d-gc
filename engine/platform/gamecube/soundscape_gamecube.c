/*
 * Lost Coast soundscapes (Source env_soundscape) on the GameCube.
 *
 * The rules come from the game: tools/bake_lostcoast_soundscape.py flattens
 * scripts/soundscapes_lostcoast.txt for each env_soundscape in the map into
 * media/ss_<map>.gcs. Every rule is a Source "playrandom": every `time`
 * seconds one wave of the rule's list plays whole, at a random volume and
 * pitch, either unpositioned or from a random point on a 36-unit ring around
 * the listener. Scheduling follows game/client/c_soundscape.cpp: the first
 * play of a rule comes 0.5 x a random interval after its soundscape starts.
 *
 * Waves are 22.05 kHz mono IMA ADPCM kept in ARAM (the heap has none to
 * spare). Voices decode straight out of ARAM through one 1 KB window and
 * are added to the mixer's paint buffer, so they share its volume and clip.
 *
 * The same pack carries the few sounds the game code plays itself (a Combine
 * soldier's SMG shot): GC_SoundscapeGameSound plays one by its sample path
 * from where its entity stands, on the same voices.
 */
#include "platform/platform.h"

#if XASH_GAMECUBE

#include "common.h"
#include "client.h"
#include "sound.h"
#include "platform/gamecube/mem_gamecube.h"

#define GC_SS_MAX_ENTS		8
#define GC_SS_MAX_RULES		48
#define GC_SS_MAX_REFS		256
#define GC_SS_MAX_WAVES		48
#define GC_SS_VOICES		10	/* the soundscape's rules take the first GC_SS_RULE_VOICES, game sounds the rest */
#define GC_SS_RULE_VOICES	6
#define GC_SS_MAX_NAMED		8
#define GC_SS_WINDOW		1024
#define GC_SS_RING		36.0f	/* DEFAULT_SOUND_RADIUS */

typedef struct { int16_t org[3]; uint16_t radius, first_rule, n_rules; uint32_t pad; } gc_ss_ent_t;
typedef struct
{
	uint16_t	tmin, tmax;	/* 1/100 s */
	uint8_t		vmin, vmax, pmin, pmax, mode, lvl;
	int16_t		pos[3];
	uint16_t	first_ref;
	uint8_t		n_ref, pad[5];
} gc_ss_rule_t;
typedef struct { uint32_t ofs, samples, pad; } gc_ss_wave_t;
typedef struct
{
	uint32_t	base;		/* ARAM address of the wave */
	uint32_t	samples, pos;	/* total, next to decode */
	uint32_t	frac, step;	/* 16.16 source samples per output sample */
	int		pred, index, s0, s1;
	int		vol_l, vol_r;	/* 0..256 */
} gc_ss_voice_t;

static const int16_t gc_ss_step[89] =
{
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
	73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
	449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
	2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
	9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};
static const int8_t gc_ss_index[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static gc_ss_ent_t gc_ss_ents[GC_SS_MAX_ENTS];
static gc_ss_rule_t gc_ss_rules[GC_SS_MAX_RULES];
static uint16_t gc_ss_refs[GC_SS_MAX_REFS];
static gc_ss_wave_t gc_ss_waves[GC_SS_MAX_WAVES];
static float gc_ss_next[GC_SS_MAX_RULES];
static gc_ss_voice_t gc_ss_voice[GC_SS_VOICES];
static byte gc_ss_win[GC_SS_WINDOW] __attribute__(( aligned( 32 )));
static int gc_ss_n_ent, gc_ss_n_rule, gc_ss_n_ref, gc_ss_n_wave, gc_ss_rate;
static int gc_ss_state;		/* 0 untried, 1 ready, 2 copying, -1 absent */
static int gc_ss_cur = -1;	/* active env_soundscape */
static uint32_t gc_ss_aram;
static unsigned gc_ss_played;
static uint32_t gc_ss_named[GC_SS_MAX_NAMED];	/* FNV-1a of the sample path */
static int gc_ss_n_named;
/* The pack is about 1.4 MB. Copying it in one host frame held the shoreline
 * on the first picture (watchdog: host frames stuck, stage still "Flipper
 * present", GP idle). One slice per frame, then the world presents again. */
#define GC_SS_SLICE		(32u * 1024u)
static file_t *gc_ss_file;
static char gc_ss_path[64];
static uint32_t gc_ss_data_bytes;
static uint32_t gc_ss_copied;
static int gc_ss_slices;
static double gc_ss_copy_t0;

static void GC_SoundscapeClose( void )
{
	if( gc_ss_file )
	{
		FS_Close( gc_ss_file );
		gc_ss_file = NULL;
	}
}

static void GC_SoundscapeGiveUp( int step )
{
	GC_SoundscapeClose();
	gc_ss_state = -1;
	Con_Reportf( "Xash3D GameCube: soundscape pack %s FAILED (step %d, refs %d, %u Kb): %d entities, %d rules, %d waves (%d game sounds), %d Hz\n",
		gc_ss_path, step, gc_ss_n_ref, gc_ss_data_bytes / 1024u,
		gc_ss_n_ent, gc_ss_n_rule, gc_ss_n_wave, gc_ss_n_named, gc_ss_rate );
	GC_AramReport( "soundscape" );
}

/* True once the pack is in ARAM. Each call while it is still copying moves
 * one slice, then returns so the caller can present another frame. */
static qboolean GC_SoundscapePump( void )
{
	if( gc_ss_state == 1 )
		return true;
	if( gc_ss_state < 0 )
		return false;

	GC_WatchdogMark( "soundscape load" );
	if( gc_ss_state == 0 )
	{
		uint32_t hdr[8], data_ofs = 0, data_bytes = 0;
		int step = 0;

		gc_ss_state = -1;
		Q_snprintf( gc_ss_path, sizeof( gc_ss_path ), "media/ss_%s.gcs", clgame.mapname );
		gc_ss_file = FS_Open( gc_ss_path, "rb", false );
		if( !gc_ss_file )
		{
			Con_Reportf( "Xash3D GameCube: soundscape pack %s absent\n", gc_ss_path );
			return false;
		}
		if( FS_Read( gc_ss_file, hdr, 32 ) == 32 && hdr[0] == 0x47435353u )	/* "GCSS" */
		{
			gc_ss_n_ent = (int)( hdr[1] & 0xffffu );
			gc_ss_n_rule = (int)( hdr[2] >> 16 );
			gc_ss_n_wave = (int)( hdr[2] & 0xffffu );
			gc_ss_n_ref = (int)( hdr[3] >> 16 );
			gc_ss_rate = (int)( hdr[3] & 0xffffu );
			data_ofs = hdr[4];
			data_bytes = hdr[5];
			gc_ss_n_named = Q_min( (int)( hdr[6] >> 16 ), GC_SS_MAX_NAMED );
			step = 1;
			if( gc_ss_n_ent <= GC_SS_MAX_ENTS && gc_ss_n_rule <= GC_SS_MAX_RULES
				&& gc_ss_n_wave <= GC_SS_MAX_WAVES && gc_ss_n_ref <= GC_SS_MAX_REFS
				&& gc_ss_rate > 0 && !( data_bytes & 31u ) && ( step = 2 )
				&& FS_Read( gc_ss_file, gc_ss_ents, gc_ss_n_ent * 16 ) == gc_ss_n_ent * 16
				&& FS_Read( gc_ss_file, gc_ss_rules, gc_ss_n_rule * 24 ) == gc_ss_n_rule * 24
				&& FS_Read( gc_ss_file, gc_ss_refs, (( gc_ss_n_ref * 2 ) + 31 ) & ~31 ) > 0
				&& FS_Read( gc_ss_file, gc_ss_waves, gc_ss_n_wave * 12 ) == gc_ss_n_wave * 12 && ( step = 3 )
				&& ( !gc_ss_n_named || ( FS_Seek( gc_ss_file, (fs_offset_t)((( gc_ss_n_wave * 12 + 31 ) & ~31 ) - gc_ss_n_wave * 12 ), SEEK_CUR ) == 0
					&& FS_Read( gc_ss_file, gc_ss_named, gc_ss_n_named * 4 ) == gc_ss_n_named * 4 ))
				&& FS_Seek( gc_ss_file, (fs_offset_t)data_ofs, SEEK_SET ) == 0 && ( step = 4 )
				&& ( gc_ss_aram = GC_AramReserveTagged( data_bytes + GC_SS_WINDOW, "soundscape" )) != 0 )
			{
				gc_ss_data_bytes = data_bytes;
				gc_ss_copied = 0;
				gc_ss_slices = 0;
				gc_ss_copy_t0 = Platform_DoubleTime();
				gc_ss_state = 2;
			}
		}
		if( gc_ss_state != 2 )
		{
			GC_SoundscapeGiveUp( step );
			return false;
		}
	}

	{
		uint32_t ncopy = 0;

		gc_ss_slices++;
		while( gc_ss_copied < gc_ss_data_bytes && ncopy < GC_SS_SLICE )
		{
			const uint32_t n = Q_min( (uint32_t)GC_SS_WINDOW, gc_ss_data_bytes - gc_ss_copied );

			if( FS_Read( gc_ss_file, gc_ss_win, n ) != (fs_offset_t)n )
			{
				GC_SoundscapeGiveUp( 4 );
				return false;
			}
			GC_AramTransfer( gc_ss_aram + gc_ss_copied, gc_ss_win, n, true );
			gc_ss_copied += n;
			ncopy += n;
		}
		if( gc_ss_copied < gc_ss_data_bytes )
			return false;
		GC_SoundscapeClose();
		gc_ss_state = 1;
		Con_Reportf( "Xash3D GameCube: soundscape pack %s ready (step 4, refs %d, %u Kb): %d entities, %d rules, %d waves (%d game sounds), %d Hz\n",
			gc_ss_path, gc_ss_n_ref, gc_ss_data_bytes / 1024u,
			gc_ss_n_ent, gc_ss_n_rule, gc_ss_n_wave, gc_ss_n_named, gc_ss_rate );
		Con_Reportf( "Xash3D GameCube: soundscape copy %u Kb in %.0f ms over %d slices\n",
			gc_ss_data_bytes / 1024u,
			( Platform_DoubleTime() - gc_ss_copy_t0 ) * 1000.0, gc_ss_slices );
		return true;
	}
}

static float GC_SoundscapeInterval( const gc_ss_rule_t *r )
{
	return COM_RandomFloat( (float)r->tmin, (float)r->tmax ) * 0.01f;
}

static void GC_SoundscapePlay( const gc_ss_rule_t *r )
{
	const gc_ss_wave_t *w;
	gc_ss_voice_t *v = NULL;
	float vol, pitch, pan = 0.0f;
	int i;

	if( !r->n_ref || r->mode == 2 )
		return;	/* fixed positions: none resolve in this map (suppressed in retail too) */
	w = &gc_ss_waves[gc_ss_refs[r->first_ref + COM_RandomLong( 0, r->n_ref - 1 )] % GC_SS_MAX_WAVES];
	if( !w->samples )
		return;
	for( i = 0; i < GC_SS_RULE_VOICES; i++ )
	{
		if( !gc_ss_voice[i].samples )
		{
			v = &gc_ss_voice[i];
			break;
		}
	}
	if( !v )
		return;
	vol = COM_RandomFloat( (float)r->vmin, (float)r->vmax ) * ( 1.0f / 255.0f );
	pitch = COM_RandomFloat( (float)r->pmin, (float)r->pmax ) * 0.01f;
	if( r->mode == 1 )
	{
		/* origin + 36 * ( cos * right + sin * forward ): only the bearing
		 * matters at that range, and its right component is the cosine. */
		pan = cosf( COM_RandomFloat( -180.0f, 180.0f ) * ( M_PI_F / 180.0f ));
	}
	memset( v, 0, sizeof( *v ));
	v->base = gc_ss_aram + w->ofs;
	v->step = (uint32_t)( 65536.0f * pitch * (float)gc_ss_rate / (float)SOUND_DMA_SPEED );
	if( r->mode == 1 )
	{
		/* Two-speaker spatialization: each side gets half the volume
		 * swung by the bearing's right component. */
		v->vol_l = (int)( 256.0f * vol * 0.5f * ( 1.0f - pan ));
		v->vol_r = (int)( 256.0f * vol * 0.5f * ( 1.0f + pan ));
	}
	else
		v->vol_l = v->vol_r = (int)( 256.0f * vol );
	v->samples = w->samples;
	gc_ss_played++;
}

/* A sound the game code plays (pfnEmitSound on the world-render route, where
 * no client reads svc_sound): one of the pack's named waves, from `org`,
 * spatialized once as S_SpatializeChannel does (the camera is the listener
 * on this route), on a free game-sound voice or the one nearest its end.
 * pitch 100 = as recorded. False when the pack has no such wave. */
qboolean GC_SoundscapeGameSound( const char *sample, const float *org, float vol, float attn, int pitch )
{
	uint32_t h = 0x811c9dc5u;
	const char *c;
	gc_ss_voice_t *v = NULL;
	vec3_t dir, right;
	float dist, dot = 0.0f, l, r;
	int i, w = -1;

	/* (not before the map's client is up: a load then would name no map)
	 * Still copying: not a miss. The shot can play once the pack is in. */
	if( gc_ss_state == 2 )
		return false;
	if( !sample || cls.state != ca_active || gc_ss_state != 1 )
	{
		static int miss;
		if( miss++ < 3 )
			Con_Reportf( "Xash3D GameCube: game sound %s: no pack (state %d)\n", sample ? sample : "-", (int)cls.state );
		return false;
	}
	while( *sample == '*' || *sample == '!' || *sample == '^' || *sample == ')' || *sample == '#' )
		sample++;
	for( c = sample; *c; c++ )
		h = ( h ^ (uint32_t)Q_tolower( *c )) * 0x01000193u;
	for( i = 0; i < gc_ss_n_named; i++ )
		if( gc_ss_named[i] == h )
			w = gc_ss_n_wave - gc_ss_n_named + i;
	if( w < 0 || !gc_ss_waves[w].samples )
	{
		static int miss2;
		if( miss2++ < 3 )
			Con_Reportf( "Xash3D GameCube: game sound %s not in the pack (%08x, %d named)\n", sample, h, gc_ss_n_named );
		return false;
	}
	for( i = GC_SS_RULE_VOICES; i < GC_SS_VOICES; i++ )
	{
		gc_ss_voice_t *t = &gc_ss_voice[i];

		if( !t->samples )
		{
			v = t;
			break;
		}
		if( !v || t->samples - t->pos < v->samples - v->pos )
			v = t;
	}
	VectorSubtract( org, refState.vieworg, dir );
	dist = VectorNormalizeLength( dir ) * attn / 1000.0f;	/* SND_CLIP_DISTANCE */
	if( attn > 0.0f )
	{
		AngleVectors( refState.viewangles, NULL, right, NULL );
		dot = DotProduct( right, dir );
	}
	l = bound( 0.0f, ( 1.0f - dist ) * ( 1.0f - dot ), 1.0f ) * vol;
	r = bound( 0.0f, ( 1.0f - dist ) * ( 1.0f + dot ), 1.0f ) * vol;
	if( l <= 0.0f && r <= 0.0f )
		return true;	/* out of earshot */
	memset( v, 0, sizeof( *v ));
	v->base = gc_ss_aram + gc_ss_waves[w].ofs;
	v->step = (uint32_t)( 65536.0f * (float)pitch * 0.01f * (float)gc_ss_rate / (float)SOUND_DMA_SPEED );
	v->vol_l = (int)( 256.0f * l );
	v->vol_r = (int)( 256.0f * r );
	v->samples = gc_ss_waves[w].samples;
	return true;
}

/* Add the playing voices to `count` stereo frames of the paint buffer. */
void GC_SoundscapeMix( int *paint, int count, int gain )
{
	int i, n;

	if( gc_ss_state != 1 )
		return;
	for( i = 0; i < GC_SS_VOICES; i++ )
	{
		gc_ss_voice_t *v = &gc_ss_voice[i];
		uint32_t win0 = 0xffffffffu;
		const int gl = ( v->vol_l * gain ) >> 8, gr = ( v->vol_r * gain ) >> 8;

		if( !v->samples )
			continue;
		for( n = 0; n < count; n++ )
		{
			int s;

			v->frac += v->step;
			while( v->frac >= 65536u )
			{
				v->frac -= 65536u;
				v->s0 = v->s1;
				if( v->pos < v->samples )
				{
					const uint32_t byte_i = v->pos >> 1;
					int code, st, d;

					/* (win0 starts at ~0: byte_i - win0 wraps to byte_i + 1, so
					 * without the first test a voice decoded the previous
					 * voice's window until its own byte 1023) */
					if( win0 == 0xffffffffu || byte_i - win0 >= GC_SS_WINDOW )
					{
						win0 = byte_i & ~31u;
						GC_AramTransfer( v->base + win0, gc_ss_win, GC_SS_WINDOW, false );
					}
					code = gc_ss_win[byte_i - win0];
					code = ( v->pos & 1 ) ? ( code & 15 ) : ( code >> 4 );
					st = gc_ss_step[v->index];
					d = st >> 3;
					if( code & 4 ) d += st;
					if( code & 2 ) d += st >> 1;
					if( code & 1 ) d += st >> 2;
					v->pred += ( code & 8 ) ? -d : d;
					if( v->pred > 32767 ) v->pred = 32767;
					else if( v->pred < -32768 ) v->pred = -32768;
					v->index += gc_ss_index[code & 7];
					if( v->index < 0 ) v->index = 0;
					else if( v->index > 88 ) v->index = 88;
					v->s1 = v->pred;
					v->pos++;
				}
				else if( v->pos++ > v->samples )
				{
					v->samples = 0;	/* tail interpolated out: voice is free */
					break;
				}
				else
					v->s1 = 0;
			}
			if( !v->samples )
				break;
			s = v->s0 + ((( v->s1 - v->s0 ) * (int)( v->frac >> 4 )) >> 12 );
			paint[n * 2 + 0] += ( s * gl ) >> 8;
			paint[n * 2 + 1] += ( s * gr ) >> 8;
		}
	}
}

void GC_CapFacesSoundscapeArm( void )
{
}

void GC_CapFacesSoundscapeFrame( void )
{
	extern int GC_SecondPicturePresented( void );
	static int tick;
	const float now = (float)host.realtime;
	const float *eye = refState.vieworg;
	int i, best = -1;
	float best_d = 0.0f;

	/* The first call falls between the first picture and the second.
	 * Opening the pack and moving its first slice was most of that gap.
	 * The pack still streams, starting once that picture is up. */
	if( !GC_SecondPicturePresented() )
	{
		static int waited;

		if( !waited )
		{
			waited = 1;
			Con_Reportf( "Xash3D GameCube: soundscape waits for the second picture\n" );
		}
		return;
	}

	if( cls.state != ca_active || !GC_SoundscapePump( ))
		return;
	/* The env_soundscape whose radius holds the listener takes over; the
	 * current one stays until another does. (The retail server also wants a
	 * clear line of sight to the entity.) */
	for( i = 0; i < gc_ss_n_ent; i++ )
	{
		const gc_ss_ent_t *e = &gc_ss_ents[i];
		const float dx = eye[0] - (float)e->org[0], dy = eye[1] - (float)e->org[1];
		const float dz = eye[2] - (float)e->org[2];
		const float d = dx * dx + dy * dy + dz * dz;

		if( d <= (float)e->radius * (float)e->radius && ( best < 0 || d < best_d ))
		{
			best = i;
			best_d = d;
		}
	}
	if( best >= 0 && best != gc_ss_cur )
	{
		const gc_ss_ent_t *e = &gc_ss_ents[best];

		gc_ss_cur = best;
		for( i = 0; i < e->n_rules && e->first_rule + i < GC_SS_MAX_RULES; i++ )
			gc_ss_next[e->first_rule + i] = now + 0.5f * GC_SoundscapeInterval( &gc_ss_rules[e->first_rule + i] );
		Con_Reportf( "Xash3D GameCube: soundscape entity %d active (%d rules)\n", best, (int)e->n_rules );
	}
	if( gc_ss_cur >= 0 )
	{
		const gc_ss_ent_t *e = &gc_ss_ents[gc_ss_cur];

		for( i = 0; i < e->n_rules && e->first_rule + i < GC_SS_MAX_RULES; i++ )
		{
			const int ri = e->first_rule + i;

			if( now < gc_ss_next[ri] )
				continue;
			GC_SoundscapePlay( &gc_ss_rules[ri] );
			gc_ss_next[ri] = now + GC_SoundscapeInterval( &gc_ss_rules[ri] );
		}
	}
	if(( ++tick & 255 ) == 0 )
	{
		extern void S_GCLogAudioTelemetry( const char *tag );

		Con_Reportf( "Xash3D GameCube: soundscape played=%u\n", gc_ss_played );
		S_GCLogAudioTelemetry( "soundscape-tick" );
	}
}

#else

void GC_CapFacesSoundscapeArm( void )
{
}

void GC_CapFacesSoundscapeFrame( void )
{
}

#endif
