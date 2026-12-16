/*
card_gamecube.c - save the player's name and settings to a memory card, and read them back

Rules (the player's saves are not ours to risk):
  * Saving and loading NEVER format a card. A card that is blank, from another region or broken answers
    GC_CARD_NEEDS_FORMAT; only gc_card_format, which the menu runs after the player has answered "Format" in a
    dialog that says what it erases, formats it, and only straight after a NEEDS_FORMAT answer.
  * Nothing is written without the player asking (the Options pages call gc_card_save when they close).
  * One file, "DayOfDefeat_Settings", one sector. Another file on the card is never touched.
Commands: gc_card_save, gc_card_load, gc_card_format confirmed. Cvar gc_card_status shows the last result.
*/
#include "common.h"
#include "client.h"

#if XASH_GAMECUBE
#include <gccore.h>
#include <ogc/card.h>
#include <malloc.h>
#include <string.h>
#include "settings_blob.h"
#include "card_art.h"

/* libogc2 renamed libogc's CARD_WORKAREA_SIZE to CARD_WORKAREA. */
#ifndef CARD_WORKAREA_SIZE
#define CARD_WORKAREA_SIZE CARD_WORKAREA
#endif

/* Per-game identity.  The card file name, the IPL comment and CARD_Init's
 * game/maker codes were Day of Defeat's in every build, so the Half-Life
 * disc saved as "Day of Defeat GameCube".  The codes now come from the disc
 * header the IPL copies to 0x80000000; the name and comment from the game's
 * gameinfo title.  Day of Defeat keeps its original file name so existing
 * saves still load. */
static char gc_card_file[CARD_FILENAMELEN + 1];
static char gc_card_comment[33];

static void GC_CardIdentity( void )
{
	const char *title = ( GI && GI->title[0] ) ? GI->title : "Xash3D";
	char *d;
	const char *s;

	if( GI && !Q_stricmp( GI->gamefolder, "dod" ))
		Q_strncpy( gc_card_file, "DayOfDefeat_Settings", sizeof( gc_card_file ));
	else
	{
		/* "Half-Life" -> "Half-Life_Settings": keep the title's own letters. */
		for( d = gc_card_file, s = title; *s && d < gc_card_file + sizeof( gc_card_file ) - 10; s++ )
			if( *s != ' ' )
				*d++ = *s;
		Q_strncpy( d, "_Settings", sizeof( gc_card_file ) - ( d - gc_card_file ));
	}
	Q_snprintf( gc_card_comment, sizeof( gc_card_comment ), "%s GameCube", title );
}
#define GC_CARD_FILE ( GC_CardIdentity(), gc_card_file )

/* File layout inside the one sector (what the IPL card manager reads, see CARD_SetStatus below):
 *   0     comment block, 64 bytes (two 32 character lines)
 *   64    banner  CI8 96x32 (3072) + palette (512)
 *   3648  icon    CI8 32x32 (1024) + palette (512)
 *   5632  our settings blob (settings_blob.h)
 */
#define GC_CARD_OFF_COMMENT 0
#define GC_CARD_OFF_ART     64
#define GC_CARD_OFF_BLOB    5632

typedef enum
{
	GC_CARD_OK = 0,
	GC_CARD_NO_CARD,
	GC_CARD_NEEDS_FORMAT,
	GC_CARD_NO_SPACE,
	GC_CARD_NO_SAVE,
	GC_CARD_BAD_SAVE,
	GC_CARD_ERROR
} gc_card_status_t;

static const char *const gc_card_text[] =
{
	"saved", "no memory card in slot A", "the card must be formatted first", "not enough space on the card",
	"no saved settings on the card", "the saved settings are damaged", "card error"
};

static CVAR_DEFINE_AUTO( gc_card_status, "", FCVAR_READ_ONLY, "memory card: result of the last save / load" );
static CVAR_DEFINE_AUTO( gc_ach, "", 0, "DoD achievement progress as hex (written by the game DLL, saved with the settings)" );
static qboolean gc_card_silent;           // gc_card_load silent: no result text for "no card" / "no file" (start-up load)
static qboolean gc_card_unchanged;        // the last save found the same settings already on the card and wrote nothing
static qboolean gc_card_format_allowed; // set only by a NEEDS_FORMAT answer, consumed by gc_card_format
static unsigned char *gc_card_work;      // 40 KiB work area, held while mounted only
/* saved values whose cvar does not exist yet (the client library registers sensitivity), by key index */
static char gc_card_pending[8][32];

/* Called after the client library has registered its cvars. */
void GC_CardApplyPending( void )
{
	int i;

	for( i = 0; i < gc_settings_key_count && i < 8; i++ )
	{
		convar_t *var;

		if( !gc_card_pending[i][0] || !( var = Cvar_FindVar( gc_settings_keys[i] )))
			continue;
		Cvar_DirectSet( var, gc_card_pending[i] );
		gc_card_pending[i][0] = 0;
	}
}

extern void *GC_CardScratch( size_t size );
static unsigned char *gc_card_scratch;   // set while the video staging buffer stands in for the heap

/* Half-Life does not have 48 KiB of heap to spare, even at start-up. */
static qboolean GC_CardAllocWork( void )
{
	gc_card_scratch = NULL;
	gc_card_work = memalign( 32, CARD_WORKAREA_SIZE );
	if( !gc_card_work )
		gc_card_work = gc_card_scratch = GC_CardScratch( CARD_WORKAREA_SIZE );
	return gc_card_work != NULL;
}

static void GC_CardFreeWork( void )
{
	if( !gc_card_scratch )
		free( gc_card_work );
	gc_card_work = gc_card_scratch = NULL;
}

/* the sector sits behind the work area when that is the staging buffer */
static unsigned char *GC_CardAllocSector( u32 size )
{
	unsigned char *p, *base;

	if( !gc_card_scratch )
	{
		p = memalign( 32, size );
		if( p )
			return p;
	}
	base = GC_CardScratch( CARD_WORKAREA_SIZE + size );
	return base ? base + CARD_WORKAREA_SIZE : NULL;
}

static void GC_CardFreeSector( unsigned char *p )
{
	unsigned char *base = GC_CardScratch( CARD_WORKAREA_SIZE );

	if( p != base + CARD_WORKAREA_SIZE )
		free( p );
}

static void GC_CardResult( gc_card_status_t st, const char *ok_text )
{
	const char *text = st == GC_CARD_OK ? ok_text : gc_card_text[st];

	if( gc_card_silent && ( st == GC_CARD_NO_CARD || st == GC_CARD_NO_SAVE || st == GC_CARD_NEEDS_FORMAT ))
		return;
	Cvar_FullSet( gc_card_status.name, text, FCVAR_READ_ONLY );
	Con_Reportf( "Xash3D GameCube: memory card: %s\n", text );
}

static void GC_CardUnmount( void )
{
	CARD_Unmount( CARD_SLOTA );
	GC_CardFreeWork();
}

/* libogc keeps a card that needs formatting attached to the work area. With for_format that mount is kept for
 * CARD_Format and the caller unmounts; otherwise the slot is released before the work area is. */
static gc_card_status_t GC_CardMountEx( qboolean for_format )
{
	s32 mem = 0, sect = 0, ret;

	ret = CARD_ProbeEx( CARD_SLOTA, &mem, &sect );
	if( ret == CARD_ERROR_NOCARD || ret == CARD_ERROR_WRONGDEVICE )
		return GC_CARD_NO_CARD;
	if( ret < 0 && ret != CARD_ERROR_BROKEN && ret != CARD_ERROR_ENCODING )
		return GC_CARD_ERROR;
	if( !GC_CardAllocWork( ))
		return GC_CARD_ERROR;
	ret = CARD_Mount( CARD_SLOTA, gc_card_work, NULL );
	if( ret == CARD_ERROR_READY || ret == CARD_ERROR_UNLOCKED )
		return GC_CARD_OK;
	if( ret == CARD_ERROR_BROKEN || ret == CARD_ERROR_ENCODING )
	{
		if( !for_format )
			GC_CardUnmount();
		return GC_CARD_NEEDS_FORMAT;
	}
	GC_CardFreeWork();
	return ret == CARD_ERROR_NOCARD ? GC_CARD_NO_CARD : GC_CARD_ERROR;
}

static gc_card_status_t GC_CardMount( void )
{
	return GC_CardMountEx( false );
}

static void GC_CardFillArt( unsigned char *sector )
{
	unsigned char *p = sector + GC_CARD_OFF_ART;
	int i;

	GC_CardIdentity();
	Q_strncpy( (char *)sector + GC_CARD_OFF_COMMENT, gc_card_comment, 32 );
	Q_strncpy( (char *)sector + GC_CARD_OFF_COMMENT + 32, "Name and settings", 32 );
	memcpy( p, gc_card_banner_pixels, sizeof( gc_card_banner_pixels ));
	p += sizeof( gc_card_banner_pixels );
	for( i = 0; i < 256; i++, p += 2 ) { p[0] = gc_card_banner_tlut[i] >> 8; p[1] = gc_card_banner_tlut[i] & 255; }
	memcpy( p, gc_card_icon_pixels, sizeof( gc_card_icon_pixels ));
	p += sizeof( gc_card_icon_pixels );
	for( i = 0; i < 256; i++, p += 2 ) { p[0] = gc_card_icon_tlut[i] >> 8; p[1] = gc_card_icon_tlut[i] & 255; }
}

/* Tell the IPL where the comment, banner and icon are, so the card manager shows our art. Best effort. */
static void GC_CardSetStatus( card_file *file )
{
	card_stat stat;

	if( CARD_GetStatus( CARD_SLOTA, file->filenum, &stat ) != CARD_ERROR_READY )
		return;
	stat.icon_addr = GC_CARD_OFF_ART;
	stat.comment_addr = GC_CARD_OFF_COMMENT;
	CARD_SetBannerFmt( &stat, CARD_BANNER_CI );
	CARD_SetIconFmt( &stat, 0, CARD_ICON_CI );
	CARD_SetIconSpeed( &stat, 0, CARD_SPEED_SLOW );
	CARD_SetIconFmt( &stat, 1, CARD_ICON_NONE );
	CARD_SetStatus( CARD_SLOTA, file->filenum, &stat );
}

static gc_card_status_t GC_CardSave( void )
{
	gc_setting_t items[8];
	unsigned char blob[GC_SETTINGS_MAX_BLOB];
	unsigned char *sector = NULL;
	card_file file;
	u32 sect_size = 0;
	int i, n, len;
	gc_card_status_t st = GC_CardMount();
	s32 ret;

	gc_card_unchanged = false;
	if( st != GC_CARD_OK )
		return st;
	for( i = 0, n = 0; i < gc_settings_key_count && n < 8; i++ )
	{
		items[n].key = gc_settings_keys[i];
		/* a loaded value still waiting for its cvar is kept, not dropped from the file */
		Q_strncpy( items[n].value, Cvar_FindVar( gc_settings_keys[i] ) ? Cvar_VariableString( gc_settings_keys[i] )
			: gc_card_pending[i], sizeof( items[n].value ));
		/* one unstorable character must not make the packer refuse every setting */
		GC_SettingsSanitize( items[n].value );
		if( items[n].value[0] )
			n++;
	}
	len = GC_SettingsPack( blob, sizeof( blob ), items, n );
	if( !len || CARD_GetSectorSize( CARD_SLOTA, &sect_size ) < 0 || sect_size < GC_CARD_OFF_BLOB + GC_SETTINGS_MAX_BLOB )
	{
		GC_CardUnmount();
		return GC_CARD_ERROR;
	}
	sector = GC_CardAllocSector( sect_size );
	if( !sector )
	{
		GC_CardUnmount();
		return GC_CARD_ERROR;
	}
	/* every Options page saves when it closes: do not wear the card when nothing changed */
	if( CARD_Open( CARD_SLOTA, GC_CARD_FILE, &file ) == CARD_ERROR_READY )
	{
		gc_card_unchanged = CARD_Read( &file, sector, sect_size, 0 ) == CARD_ERROR_READY
			&& !memcmp( sector + GC_CARD_OFF_BLOB, blob, (size_t)len );
		CARD_Close( &file );
		if( gc_card_unchanged )
		{
			GC_CardFreeSector( sector );
			GC_CardUnmount();
			return GC_CARD_OK;
		}
	}
	memset( sector, 0, sect_size );
	memcpy( sector + GC_CARD_OFF_BLOB, blob, (size_t)len );
	GC_CardFillArt( sector );
	ret = CARD_Open( CARD_SLOTA, GC_CARD_FILE, &file );
	if( ret == CARD_ERROR_NOFILE )
		ret = CARD_Create( CARD_SLOTA, GC_CARD_FILE, sect_size, &file );
	if( ret == CARD_ERROR_READY )
	{
		ret = CARD_Write( &file, sector, sect_size, 0 );
		if( ret == CARD_ERROR_READY )
			GC_CardSetStatus( &file );
		CARD_Close( &file );
	}
	GC_CardFreeSector( sector );
	GC_CardUnmount();
	if( ret == CARD_ERROR_READY )
		return GC_CARD_OK;
	if( ret == CARD_ERROR_INSSPACE || ret == CARD_ERROR_NOENT || ret == CARD_ERROR_LIMIT )
		return GC_CARD_NO_SPACE;
	return GC_CARD_ERROR;
}

static gc_card_status_t GC_CardLoad( void )
{
	gc_setting_t items[8];
	unsigned char *sector = NULL;
	card_file file;
	u32 sect_size = 0;
	int i, n;
	gc_card_status_t st = GC_CardMount();
	s32 ret;

	if( st != GC_CARD_OK )
		return st;
	ret = CARD_Open( CARD_SLOTA, GC_CARD_FILE, &file );
	if( ret == CARD_ERROR_NOFILE )
	{
		GC_CardUnmount();
		return GC_CARD_NO_SAVE;
	}
	if( ret != CARD_ERROR_READY || CARD_GetSectorSize( CARD_SLOTA, &sect_size ) < 0 || sect_size < GC_CARD_OFF_BLOB + GC_SETTINGS_MAX_BLOB )
	{
		GC_CardUnmount();
		return GC_CARD_ERROR;
	}
	sector = GC_CardAllocSector( sect_size );
	if( !sector )
	{
		CARD_Close( &file );
		GC_CardUnmount();
		return GC_CARD_ERROR;
	}
	ret = CARD_Read( &file, sector, sect_size, 0 );
	CARD_Close( &file );
	GC_CardUnmount();
	if( ret != CARD_ERROR_READY )
	{
		GC_CardFreeSector( sector );
		return GC_CARD_ERROR;
	}
	n = GC_SettingsUnpack( sector + GC_CARD_OFF_BLOB, GC_SETTINGS_MAX_BLOB, items, 8 );
	GC_CardFreeSector( sector );
	if( n < 0 )
		return GC_CARD_BAD_SAVE;
	for( i = 0; i < n; i++ )
	{
		convar_t *var = Cvar_FindVar( items[i].key );
		int k;

		if( var )
		{
			Cvar_DirectSet( var, items[i].value );
			continue;
		}
		for( k = 0; k < gc_settings_key_count && k < 8; k++ )
			if( !Q_strcmp( items[i].key, gc_settings_keys[k] ) && Q_strlen( items[i].value ) < sizeof( gc_card_pending[k] ))
				Q_strncpy( gc_card_pending[k], items[i].value, sizeof( gc_card_pending[k] ));
	}
	return GC_CARD_OK;
}

/* Called once by the host after the startup configs and before the command line, so saved settings replace the
 * config defaults and an explicit +set still wins. */
void GC_CardStartupLoad( void )
{
	static qboolean done;

	if( done || !Cmd_Exists( "gc_card_load" ))
		return;
	done = true;
	Cmd_ExecuteString( "gc_card_load silent" );
}

static void GC_CardSave_f( void )
{
	const gc_card_status_t st = GC_CardSave();

	gc_card_format_allowed = st == GC_CARD_NEEDS_FORMAT;
	GC_CardResult( st, gc_card_unchanged ? "already saved" : "saved" );
}

/* host_writeconfig on a read-only disc: the Options pages send it when they close. */
void GC_CardWriteConfig_f( void )
{
	if( Sys_CheckParm( "-nowriteconfig" ) || !Cmd_Exists( "gc_card_save" ))
		return;
	GC_CardSave_f();
}

static void GC_CardLoad_f( void )
{
	gc_card_status_t st;

	/* "gc_card_load silent" is the start-up load: no card or no file is not worth a message, and it never asks anything */
	gc_card_silent = Cmd_Argc() > 1 && !Q_strcmp( Cmd_Argv( 1 ), "silent" );
	st = GC_CardLoad();
	if( gc_card_silent )
		gc_card_format_allowed = false;

	if( !gc_card_silent )
		gc_card_format_allowed = st == GC_CARD_NEEDS_FORMAT;
	GC_CardResult( st, "loaded" );
	gc_card_silent = false;
}

/* Only after the player has said yes to the format dialog: "gc_card_format confirmed" straight after a NEEDS_FORMAT. */
static void GC_CardFormat_f( void )
{
	s32 ret;
	gc_card_status_t st;

	if( Cmd_Argc() < 2 || Q_strcmp( Cmd_Argv( 1 ), "confirmed" ) || !gc_card_format_allowed )
	{
		Con_Printf( "gc_card_format: refused (the card is only formatted after the player confirms)\n" );
		return;
	}
	gc_card_format_allowed = false;
	st = GC_CardMountEx( true );
	if( st == GC_CARD_OK )
	{
		GC_CardUnmount(); // it mounts fine now (reinserted?): nothing to format, never touch a healthy card
		GC_CardResult( GC_CARD_OK, "the card is fine, nothing to format" );
		return;
	}
	if( st != GC_CARD_NEEDS_FORMAT )
	{
		GC_CardResult( st, "saved" );
		return;
	}
	ret = CARD_Format( CARD_SLOTA );
	GC_CardUnmount();
	st = ret == CARD_ERROR_READY ? GC_CardSave() : GC_CARD_ERROR;
	GC_CardResult( st, "formatted and saved" );
}

void GC_CardInit( void )
{
	static qboolean done;

	if( done )
		return;
	done = true;
	{
		/* Game and maker codes of the disc in the drive (IPL boot info). */
		char game[5], maker[3];

		memcpy( game, (const void *)0x80000000, 4 );
		game[4] = 0;
		memcpy( maker, (const void *)0x80000004, 2 );
		maker[2] = 0;
		CARD_Init( game, maker );
	}
	Cvar_RegisterVariable( &gc_card_status );
	Cvar_RegisterVariable( &gc_ach );
	Cmd_AddCommand( "gc_card_save", GC_CardSave_f, "save name and settings to the memory card in slot A" );
	Cmd_AddCommand( "gc_card_load", GC_CardLoad_f, "load name and settings from the memory card in slot A" );
	Cmd_AddCommand( "gc_card_format", GC_CardFormat_f, "format the card after the player confirmed (gc_card_format confirmed)" );
}
#else
void GC_CardInit( void ) {}
void GC_CardStartupLoad( void ) {}
void GC_CardWriteConfig_f( void ) {}
void GC_CardApplyPending( void ) {}
#endif
