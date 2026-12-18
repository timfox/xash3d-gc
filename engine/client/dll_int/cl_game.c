/*
cl_game.c - client dll interaction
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

#if XASH_SDL == 2
#include <SDL.h> // SDL_GetWindowPosition
#elif XASH_SDL == 3
#include <SDL3/SDL.h> // SDL_GetWindowPosition
#endif // XASH_SDL

#include "common.h"
#if XASH_GAMECUBE
#include "gamecube/mem_gamecube.h"
#endif
#include "client.h"
#include "const.h"
#include "triangleapi.h"
#include "r_studioint.h"
#include "mod_local.h"
#include "r_efx.h"
#include "demo_api.h"
#include "ivoicetweak.h"
#include "pm_local.h"
#include "cl_tent.h"
#include "input.h"
#include "shake.h"
#include "sprite.h"
#include "library.h"
#include "vgui_draw.h"
#include "sound.h"		// SND_STOP_LOOPING
#include "platform/platform.h"

#if XASH_GAMECUBE
static convar_t *gc_mohaa_hint_draw;
static cl_font_t gc_mohaa_hint_font;

static cl_font_t *CL_GetConsoleDrawFont( void )
{
	cl_font_t *font = Con_GetFont( con_fontsize.value );
	int i;
	if( !gc_mohaa_hint_draw )
		gc_mohaa_hint_draw = Cvar_Get( "gc_mohaa_hint_draw", "0", 0, "draw the active MOHAA tip with the compact retail font scale" );
	if( !font || !font->valid )
		font = &cls.creditsFont;
	if( !gc_mohaa_hint_draw || !gc_mohaa_hint_draw->value || !font || !font->valid )
		return font;
	gc_mohaa_hint_font = *font;
	gc_mohaa_hint_font.scale *= 0.43f;
	gc_mohaa_hint_font.charHeight = Q_rint( font->charHeight * 0.43f );
	if( gc_mohaa_hint_font.charHeight < 1 ) gc_mohaa_hint_font.charHeight = 1;
	for( i = 0; i < 256; i++ )
	{
		const int width = font->charWidths[i] ? Q_rint( font->charWidths[i] * 0.43f ) : 0;
		gc_mohaa_hint_font.charWidths[i] = width > 0 ? width : ( font->charWidths[i] ? 1 : 0 );
	}
	return &gc_mohaa_hint_font;
}
#endif

#if XASH_GAMECUBE

/* One contiguous allocation prevents the weapon HUD list cache from
 * fragmenting the small GameCube client heap.  384 entries covers the stock
 * weapon set plus the HUD lists without changing the public cache contract. */
/* Retail New Game has measured 216 entries across the weapon/HUD lists. Keep
 * room for normal additions without reserving a 58 KiB contiguous MEM1 block
 * after map load, where that reservation can starve client initialization. */
#define GC_SPRITE_LIST_POOL_ENTRIES 256
/* Keep the bounded cache in the client image's BSS.  Reserving this from the
 * client heap after the world is loaded can fail on a fragmented heap, then a
 * later weapon list falls through to fatal Mem_Calloc. */
static client_sprite_t gc_sprite_list_pool_storage[GC_SPRITE_LIST_POOL_ENTRIES];
static client_sprite_t *gc_sprite_list_pool = gc_sprite_list_pool_storage;
static int gc_sprite_list_pool_used;
static int gc_sprite_list_pool_capacity;

static void CL_GameCubeApplySmokeClientBudgets( void )
{
	gameinfo_t *mutable_gi;
	/* MEM1 still hosts the world BSP; keep FX inside leftover heap, but do not
	 * starve HL1 of blood/sparks/tracers when gc_quality is standard+. */
	/* Default to standard when the cvar is not registered yet — smoke/low
	 * must set gc_quality 0 explicitly. HL1 on GC should not inherit the
	 * ultra-lean FX pools just because map-load memopt is on. */
	int quality = Cvar_FindVar( "gc_quality" ) ? Cvar_VariableInteger( "gc_quality" ) : 1;
	int particles = 256;
	int beams = 16;
	int tents = 64;

	if( GC_MapLoadMemoryOpt() )
	{
		if( quality <= 0 )
		{
			particles = 24;
			beams = 8;
			tents = 8;
		}
		else
		{
			/* Standard: zombie blood + weapon tracers without the retail 256/64. */
			particles = 96;
			beams = 12;
			tents = 32;
		}
	}

	/* G127: fullphysics combat needs more than the lean tracer pool;
	 * 96 coexists with HUD+SFX preload. Larger pools (192) hung the probe. */
	if( Sys_CheckParm( "-gcfullphysics" ))
		particles = Q_max( particles, 96 );

	/* -gccapture films a battle: tracers, blood and dirt streaks all draw from this
	 * pool, and the lean 16-24 starved the tracers. 256 particles are 14 Kb; the
	 * capture has no HUD and frame rate matters less than what is drawn. */
	if( Sys_CheckParm( "-gccapture" ))
	{
		/* The capture particle pool is GC_PARTICLES_CAPTURE (cl_efx.c); CL_InitParticles
		 * takes the smaller of it and GI->max_particles, so a 256 cap here kept the pool
		 * at 256 and the tracers starved. Temp ents: shell bursts, smoke, muzzle flashes
		 * and gibs all want one; CL_GCEnsureTempEntPool sizes the real pool. */
		particles = Q_max( particles, 512 );
		tents = Q_max( tents, 64 );
	}

	if( GI )
	{
		mutable_gi = (gameinfo_t *)GI;
		mutable_gi->max_particles = Q_min( mutable_gi->max_particles, particles );
		mutable_gi->max_beams = Q_min( mutable_gi->max_beams, beams );
		mutable_gi->max_tents = Q_min( mutable_gi->max_tents, tents );
		particles = mutable_gi->max_particles;
		beams = mutable_gi->max_beams;
		tents = mutable_gi->max_tents;
	}

	Con_Reportf( "Xash3D GameCube: client budgets particles=%d beams=%d tempents=%d\n",
		particles, beams, tents );
}
#endif

#define MAX_LINELENGTH	80
#define TEXT_MSGNAME	"TextMessage"

// how SDL2 appears in dependency lists of Valve's game libraries
#if XASH_WIN32
#define CLIENT_SDL2_LIBRARY "SDL2.dll"
#elif XASH_APPLE
#define CLIENT_SDL2_LIBRARY "libSDL2-2.0.0.dylib"
#else
#define CLIENT_SDL2_LIBRARY "libSDL2-2.0.so.0"
#endif

static char cl_textbuffer[MAX_TEXTCHANNELS][2048];
client_textmessage_t cl_textmessage[MAX_TEXTCHANNELS] =
{
{ .pName = "TextMessage0", .pMessage = cl_textbuffer[0] },
{ .pName = "TextMessage1", .pMessage = cl_textbuffer[1] },
{ .pName = "TextMessage2", .pMessage = cl_textbuffer[2] },
{ .pName = "TextMessage3", .pMessage = cl_textbuffer[3] },
{ .pName = "TextMessage4", .pMessage = cl_textbuffer[4] },
{ .pName = "TextMessage5", .pMessage = cl_textbuffer[5] },
{ .pName = "TextMessage6", .pMessage = cl_textbuffer[6] },
{ .pName = "TextMessage7", .pMessage = cl_textbuffer[7] },
};

static const dllfunc_t cdll_exports[] =
{
{ "Initialize", (void **)&clgame.dllFuncs.pfnInitialize },
{ "HUD_VidInit", (void **)&clgame.dllFuncs.pfnVidInit },
{ "HUD_Init", (void **)&clgame.dllFuncs.pfnInit },
{ "HUD_Shutdown", (void **)&clgame.dllFuncs.pfnShutdown },
{ "HUD_Redraw", (void **)&clgame.dllFuncs.pfnRedraw },
{ "HUD_UpdateClientData", (void **)&clgame.dllFuncs.pfnUpdateClientData },
{ "HUD_Reset", (void **)&clgame.dllFuncs.pfnReset },
{ "HUD_PlayerMove", (void **)&clgame.dllFuncs.pfnPlayerMove },
{ "HUD_PlayerMoveInit", (void **)&clgame.dllFuncs.pfnPlayerMoveInit },
{ "HUD_PlayerMoveTexture", (void **)&clgame.dllFuncs.pfnPlayerMoveTexture },
{ "HUD_ConnectionlessPacket", (void **)&clgame.dllFuncs.pfnConnectionlessPacket },
{ "HUD_GetHullBounds", (void **)&clgame.dllFuncs.pfnGetHullBounds },
{ "HUD_Frame", (void **)&clgame.dllFuncs.pfnFrame },
{ "HUD_PostRunCmd", (void **)&clgame.dllFuncs.pfnPostRunCmd },
{ "HUD_Key_Event", (void **)&clgame.dllFuncs.pfnKey_Event },
{ "HUD_AddEntity", (void **)&clgame.dllFuncs.pfnAddEntity },
{ "HUD_CreateEntities", (void **)&clgame.dllFuncs.pfnCreateEntities },
{ "HUD_StudioEvent", (void **)&clgame.dllFuncs.pfnStudioEvent },
{ "HUD_TxferLocalOverrides", (void **)&clgame.dllFuncs.pfnTxferLocalOverrides },
{ "HUD_ProcessPlayerState", (void **)&clgame.dllFuncs.pfnProcessPlayerState },
{ "HUD_TxferPredictionData", (void **)&clgame.dllFuncs.pfnTxferPredictionData },
{ "HUD_TempEntUpdate", (void **)&clgame.dllFuncs.pfnTempEntUpdate },
{ "HUD_DrawNormalTriangles", (void **)&clgame.dllFuncs.pfnDrawNormalTriangles },
{ "HUD_DrawTransparentTriangles", (void **)&clgame.dllFuncs.pfnDrawTransparentTriangles },
{ "HUD_GetUserEntity", (void **)&clgame.dllFuncs.pfnGetUserEntity },
{ "Demo_ReadBuffer", (void **)&clgame.dllFuncs.pfnDemo_ReadBuffer },
{ "CAM_Think", (void **)&clgame.dllFuncs.CAM_Think },
{ "CL_IsThirdPerson", (void **)&clgame.dllFuncs.CL_IsThirdPerson },
{ "CL_CameraOffset", (void **)&clgame.dllFuncs.CL_CameraOffset },	// unused callback. Now camera code is completely moved to the user area
{ "CL_CreateMove", (void **)&clgame.dllFuncs.CL_CreateMove },
{ "IN_ActivateMouse", (void **)&clgame.dllFuncs.IN_ActivateMouse },
{ "IN_DeactivateMouse", (void **)&clgame.dllFuncs.IN_DeactivateMouse },
{ "IN_MouseEvent", (void **)&clgame.dllFuncs.IN_MouseEvent },
{ "IN_Accumulate", (void **)&clgame.dllFuncs.IN_Accumulate },
{ "IN_ClearStates", (void **)&clgame.dllFuncs.IN_ClearStates },
{ "V_CalcRefdef", (void **)&clgame.dllFuncs.pfnCalcRefdef },
{ "KB_Find", (void **)&clgame.dllFuncs.KB_Find },
};

// optional exports
static const dllfunc_t cdll_new_exports[] = 	// allowed only in SDK 2.3 and higher
{
{ "HUD_GetStudioModelInterface", (void **)&clgame.dllFuncs.pfnGetStudioModelInterface },
{ "HUD_DirectorMessage", (void **)&clgame.dllFuncs.pfnDirectorMessage },
{ "HUD_VoiceStatus", (void **)&clgame.dllFuncs.pfnVoiceStatus },
{ "HUD_ChatInputPosition", (void **)&clgame.dllFuncs.pfnChatInputPosition },
{ "HUD_GetRenderInterface", (void **)&clgame.dllFuncs.pfnGetRenderInterface },	// Xash3D ext
{ "HUD_ClipMoveToEntity", (void **)&clgame.dllFuncs.pfnClipMoveToEntity },	// Xash3D ext
{ "IN_ClientTouchEvent", (void **)&clgame.dllFuncs.pfnTouchEvent}, // Xash3D FWGS ext
{ "IN_ClientMoveEvent", (void **)&clgame.dllFuncs.pfnMoveEvent}, // Xash3D FWGS ext
{ "IN_ClientLookEvent", (void **)&clgame.dllFuncs.pfnLookEvent}, // Xash3D FWGS ext
{ "HUD_GetSoundInterface", (void **)&clgame.dllFuncs.pfnGetSoundInterface },	// Xash3D FWGS ext
{ "Voice_StartChannel", (void **)&clgame.dllFuncs.pfnVoice_StartChannel }, // Xash3D FWGS ext
};

static void pfnSPR_DrawHoles( int frame, int x, int y, const wrect_t *prc );

/*
====================
CL_CreatePlaylist

Create a default valve playlist
====================
*/
static void CL_CreatePlaylist( const char *filename )
{
	file_t	*f;

	f = FS_Open( filename, "w", false );
	if( !f )
	{
		Con_Printf( S_ERROR "%s: can't open %s for write\n", __func__, filename );
		return;
	}

	// make standard cdaudio playlist
	FS_Print( f, "blank\n" );		// #1
	FS_Print( f, "Half-Life01.mp3\n" );	// #2
	FS_Print( f, "Prospero01.mp3\n" );	// #3
	FS_Print( f, "Half-Life12.mp3\n" );	// #4
	FS_Print( f, "Half-Life07.mp3\n" );	// #5
	FS_Print( f, "Half-Life10.mp3\n" );	// #6
	FS_Print( f, "Suspense01.mp3\n" );	// #7
	FS_Print( f, "Suspense03.mp3\n" );	// #8
	FS_Print( f, "Half-Life09.mp3\n" );	// #9
	FS_Print( f, "Half-Life02.mp3\n" );	// #10
	FS_Print( f, "Half-Life13.mp3\n" );	// #11
	FS_Print( f, "Half-Life04.mp3\n" );	// #12
	FS_Print( f, "Half-Life15.mp3\n" );	// #13
	FS_Print( f, "Half-Life14.mp3\n" );	// #14
	FS_Print( f, "Half-Life16.mp3\n" );	// #15
	FS_Print( f, "Suspense02.mp3\n" );	// #16
	FS_Print( f, "Half-Life03.mp3\n" );	// #17
	FS_Print( f, "Half-Life08.mp3\n" );	// #18
	FS_Print( f, "Prospero02.mp3\n" );	// #19
	FS_Print( f, "Half-Life05.mp3\n" );	// #20
	FS_Print( f, "Prospero04.mp3\n" );	// #21
	FS_Print( f, "Half-Life11.mp3\n" );	// #22
	FS_Print( f, "Half-Life06.mp3\n" );	// #23
	FS_Print( f, "Prospero03.mp3\n" );	// #24
	FS_Print( f, "Half-Life17.mp3\n" );	// #25
	FS_Print( f, "Prospero05.mp3\n" );	// #26
	FS_Print( f, "Suspense05.mp3\n" );	// #27
	FS_Print( f, "Suspense07.mp3\n" );	// #28
	FS_Close( f );
}

/*
====================
CL_InitCDAudio

Initialize CD playlist
====================
*/
static void CL_InitCDAudio( const char *filename )
{
	string	token;
	int	c = 0;

	if( !FS_FileExists( filename, false ))
	{
#if XASH_GAMECUBE
		if( !GCube_HasPersistentWritableStorage( ))
		{
			Con_Reportf( "Xash3D GameCube: CD audio playlist missing and writable storage unavailable, skipping %s\n", filename );
			return;
		}
#endif
		// create a default playlist
		CL_CreatePlaylist( filename );
	}

	byte *afile = FS_LoadFile( filename, NULL, false );
	if( !afile ) return;

	char *pfile = (char *)afile;

	// format: trackname\n [num]
	while(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) != NULL )
	{
		if( !Q_stricmp( token, "blank" ))
		{
			clgame.cdtracks[c][0] = '\0';
		}
		else if( token[0] == '/' ) // allow custom path
		{
			Q_strncpy( clgame.cdtracks[c], &token[1], sizeof( clgame.cdtracks[c] ));
		}
		else
		{
			Q_snprintf( clgame.cdtracks[c], sizeof( clgame.cdtracks[c] ),
				"media/%s", token );
		}

		if( ++c > MAX_CDTRACKS - 1 )
		{
			Con_Reportf( S_WARN "%s: too many tracks %i in %s\n", __func__, MAX_CDTRACKS, filename );
			break;
		}
	}

	Mem_Free( afile );
}

/*
=============
CL_AdjustXPos

adjust text by x pos
=============
*/
static int CL_AdjustXPos( float x, int width, int totalWidth )
{
	int	xPos;

	if( x == -1 )
	{
		xPos = ( clgame.scrInfo.iWidth - width ) * 0.5f;
	}
	else
	{
		if ( x < 0 )
			xPos = (1.0f + x) * clgame.scrInfo.iWidth - totalWidth;	// Alight right
		else // align left
			xPos = x * clgame.scrInfo.iWidth;
	}

	if( xPos + width > clgame.scrInfo.iWidth )
		xPos = clgame.scrInfo.iWidth - width;
	else if( xPos < 0 )
		xPos = 0;

	return xPos;
}

/*
=============
CL_AdjustYPos

adjust text by y pos
=============
*/
static int CL_AdjustYPos( float y, int height )
{
	int	yPos;

	if( y == -1 ) // centered?
	{
		yPos = ( clgame.scrInfo.iHeight - height ) * 0.5f;
	}
	else
	{
		// Alight bottom?
		if( y < 0 )
			yPos = (1.0f + y) * clgame.scrInfo.iHeight - height; // Alight bottom
		else // align top
			yPos = y * clgame.scrInfo.iHeight;
	}

	if( yPos + height > clgame.scrInfo.iHeight )
		yPos = clgame.scrInfo.iHeight - height;
	else if( yPos < 0 )
		yPos = 0;

	return yPos;
}

/*
=============
CL_CenterPrint

print centerscreen message
=============
*/
#if XASH_GAMECUBE
/* The lean GameCube route has no console font loaded, so svc_centerprint
 * (the game's centre prints) never drew. Fall back to the HudText credits
 * font, which that route keeps for env_message titles. */
cl_font_t *CL_GCCenterPrintFont( void )
{
	cl_font_t *font = Con_GetCurFont();

	if( font && font->valid )
		return font;
	CL_GCHudTextEnsureFont();
	return cls.creditsFont.valid ? &cls.creditsFont : font;
}
#endif

void CL_CenterPrint( const char *text, float y )
{
#if XASH_GAMECUBE
	cl_font_t *font = CL_GCCenterPrintFont();
#else
	cl_font_t *font = Con_GetCurFont();
#endif

	if( COM_StringEmptyOrNULL( text ) || !font || !font->valid )
		return;

	clgame.centerPrint.totalWidth = 0;
	clgame.centerPrint.time = cl.mtime[0]; // allow pause for centerprint
	Q_strncpy( clgame.centerPrint.message, text, sizeof( clgame.centerPrint.message ));

	CL_DrawStringLen( font,
		clgame.centerPrint.message,
		&clgame.centerPrint.totalWidth,
		&clgame.centerPrint.totalHeight,
		FONT_DRAW_HUD | FONT_DRAW_UTF8 );

	if( font->charHeight )
		clgame.centerPrint.lines = clgame.centerPrint.totalHeight / font->charHeight;
	else clgame.centerPrint.lines = 1;

	clgame.centerPrint.y = CL_AdjustYPos( y, clgame.centerPrint.totalHeight );
}

/*
====================
SPR_AdjustSize

draw hudsprite routine
====================
*/
void SPR_AdjustSize( float *x, float *y, float *w, float *h )
{
	if( refState.width == clgame.scrInfo.iWidth && refState.height == clgame.scrInfo.iHeight )
		return;

	// scale for screen sizes
	float xscale = refState.width / (float)clgame.scrInfo.iWidth;
	float yscale = refState.height / (float)clgame.scrInfo.iHeight;

	*x *= xscale;
	*y *= yscale;
	*w *= xscale;
	*h *= yscale;
}

static void SPR_AdjustTexCoords( int texnum, float width, float height, float *s1, float *t1, float *s2, float *t2 )
{
	const qboolean filtering = REF_GET_PARM( PARM_TEX_FILTERING, texnum );
	const int xremainder = refState.width % clgame.scrInfo.iWidth;
	const int yremainder = refState.height % clgame.scrInfo.iHeight;

#if XASH_GAMECUBE
	/* 640 HUD on the 640x480 EFB (CL_GetScreenInfo): texels map 1:1 onto
	 * EFB pixels, so no half-texel inset (it would crop and blur cells). */
	if( refState.width * 2 == clgame.scrInfo.iWidth && refState.height * 2 == clgame.scrInfo.iHeight )
	{
		*s1 /= width;
		*t1 /= height;
		*s2 /= width;
		*t2 /= height;
		return;
	}
#endif

	if(( filtering || xremainder ) && refState.width != clgame.scrInfo.iWidth )
	{
		// align to texel if scaling
		*s1 += 0.5f;
		*s2 -= 0.5f;
	}

	if(( filtering || yremainder ) && refState.height != clgame.scrInfo.iHeight )
	{
		// align to texel if scaling
		*t1 += 0.5f;
		*t2 -= 0.5f;
	}

	*s1 /= width;
	*t1 /= height;
	*s2 /= width;
	*t2 /= height;
}

/*
====================
SPR_DrawGeneric

draw hudsprite routine
====================
*/
#if XASH_GAMECUBE
/* Half-Life's retail 640 HUD (Day of Defeat keeps its own layout and lists). */
#if !( defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK )
#define GC_HUD_LIST_FILTER 1
#else
#define GC_HUD_LIST_FILTER 0
#endif
static int gc_hud_spr_draws; /* sprite draws in the current client Redraw */
static qboolean gc_hud_fullupdate_pending; /* CL_GCEnsureHudVidInit */
static int gc_hud_fullupdate_frames;
qboolean SV_GCForceClientHudUpdate( void );
#endif

static void SPR_DrawGeneric( int frame, float x, float y, float width, float height, const wrect_t *prc )
{
#if XASH_GAMECUBE
	gc_hud_spr_draws++;
#endif
	float	s1, s2, t1, t2;
	/* An explicit size scales the sprite (or its rectangle) to it; the
	 * rectangle is still clamped and normalised against the image size. */
	const qboolean sized = width > 0.0f && height > 0.0f;
	const float dest_w = width, dest_h = height;

	if(( width == -1 && height == -1 ) || ( sized && prc ))
	{
		int	w, h;

		// assume we get sizes from image
		R_GetSpriteParms( &w, &h, NULL, frame, clgame.ds.pSprite );

		width = w;
		height = h;
	}

	int texnum = R_GetSpriteTexture( clgame.ds.pSprite, frame );
	if( texnum <= 0 || texnum >= ( XASH_LOW_MEMORY ? 1024 : 8192 ))
	{
		static int gc_invalid_hud_sprite_reports;
		if( gc_invalid_hud_sprite_reports < 4 )
		{
			Con_Reportf( "Xash3D GameCube: skip invalid HUD sprite texture=%d frame=%d\n",
				texnum, frame );
			gc_invalid_hud_sprite_reports++;
		}
		return;
	}

	if( prc )
	{
		wrect_t	rc = *prc;

		// Sigh! some stupid modmakers set wrong rectangles in hud.txt
		if( rc.left < 0 || rc.left >= width ) rc.left = 0;
		if( rc.top < 0 || rc.top >= height ) rc.top = 0;
		if( rc.right <= 0 || rc.right > width ) rc.right = width;
		if( rc.bottom <= 0 || rc.bottom > height ) rc.bottom = height;

		s1 = rc.left;
		t1 = rc.top;
		s2 = rc.right;
		t2 = rc.bottom;

		// calc user-defined rectangle
		SPR_AdjustTexCoords( texnum, width, height, &s1, &t1, &s2, &t2 );
		if( sized )
		{
			width = dest_w;
			height = dest_h;
		}
		else
		{
			width = rc.right - rc.left;
			height = rc.bottom - rc.top;
		}
	}
	else
	{
		s1 = t1 = 0.0f;
		s2 = t2 = 1.0f;
	}

	// pass scissor test if supposed
	if( !CL_Scissor( &clgame.ds.scissor, &x, &y, &width, &height, &s1, &t1, &s2, &t2 ))
		return;

	// scale for screen sizes
	SPR_AdjustSize( &x, &y, &width, &height );
	ref.dllFuncs.Color4ub( clgame.ds.spriteColor[0], clgame.ds.spriteColor[1], clgame.ds.spriteColor[2], clgame.ds.spriteColor[3] );
	ref.dllFuncs.R_DrawStretchPic( x, y, width, height, s1, t1, s2, t2, texnum );
}

/*
=============
CL_DrawCenterPrint

called each frame
=============
*/
void CL_DrawCenterPrint( void )
{
#if XASH_GAMECUBE
	cl_font_t *font = CL_GCCenterPrintFont();
#else
	cl_font_t *font = Con_GetCurFont();
#endif
	byte	line[MAX_LINELENGTH];
	int	charHeight;

	if( !clgame.centerPrint.time )
		return;

	if(( cl.time - clgame.centerPrint.time ) >= scr_centertime.value )
	{
		// time expired
		clgame.centerPrint.time = 0.0f;
		return;
	}

	int y = clgame.centerPrint.y; // start y
	byte *colorDefault = g_color_table[7];
	char *pText = clgame.centerPrint.message;

	CL_DrawCharacterLen( font, 0, NULL, &charHeight );
#if XASH_GAMECUBE
	if( !font || !font->valid )
		return;
	{
		/* a dark backing so the text reads over sky and water */
		float bx = (float)CL_AdjustXPos( -1, clgame.centerPrint.totalWidth, clgame.centerPrint.totalWidth ) - 6.0f;
		float by = (float)y - 3.0f, bw = (float)clgame.centerPrint.totalWidth + 12.0f;
		float bh = (float)( clgame.centerPrint.lines * charHeight ) + 6.0f;

		ref.dllFuncs.FillRGBA( kRenderTransTexture, bx, by, bw, bh, 0, 0, 0, 140 );
	}
#endif
	CL_SetFontRendermode( font );
	CL_SetFontColor( font, colorDefault );
	for( int i = 0; i < clgame.centerPrint.lines; i++ )
	{
		int lineLength = 0;
		int width = 0;

		while( *pText && *pText != '\n' && lineLength < MAX_LINELENGTH )
		{
			int number = Con_UtfProcessChar(( byte ) * pText );
			pText++;
			if( number == 0 )
				continue;

			line[lineLength] = number;
			int charWidth;
			CL_DrawCharacterLen( font, number, &charWidth, NULL );
			width += charWidth;
			lineLength++;
		}

		if( lineLength == MAX_LINELENGTH )
			lineLength--;

		pText++; // Skip LineFeed
		line[lineLength] = 0;

		int x = CL_AdjustXPos( -1, width, clgame.centerPrint.totalWidth );

		for( int j = 0; j < lineLength; j++ )
		{
			if( x >= 0 && y >= 0 && x <= refState.width )
				x += CL_DrawCharacter( x, y, line[j], NULL, font, FONT_DRAW_HUD | FONT_DRAW_NORENDERMODE | FONT_DRAW_NOCOLOR );
		}
		y += charHeight;
	}
}

static int V_FadeAlpha( screenfade_t *sf )
{
	int alpha;

	if( cl.time > sf->fadeReset && cl.time > sf->fadeEnd )
	{
		if( !FBitSet( sf->fadeFlags, FFADE_STAYOUT ))
			return 0;
	}

	if( FBitSet( sf->fadeFlags, FFADE_STAYOUT ))
	{
		alpha = sf->fadealpha;
		if( FBitSet( sf->fadeFlags, FFADE_OUT ) && sf->fadeTotalEnd > cl.time )
		{
			alpha += sf->fadeSpeed * ( sf->fadeTotalEnd - cl.time );
		}
		else
		{
			sf->fadeEnd = cl.time + 0.1;
		}
	}
	else
	{
		alpha = sf->fadeSpeed * ( sf->fadeEnd - cl.time );
		if( FBitSet( sf->fadeFlags, FFADE_OUT ))
		{
			alpha += sf->fadealpha;
		}
	}
	alpha = bound( 0, alpha, sf->fadealpha );

	return alpha;
}

/*
=============
CL_DrawScreenFade

fill screen with specfied color
can be modulated
=============
*/
static void CL_DrawScreenFade( void )
{
	screenfade_t	*sf = &clgame.fade;
	int alpha = V_FadeAlpha( sf );

	if( !alpha )
		return;

	if( !FBitSet( sf->fadeFlags, FFADE_MODULATE ))
	{
		ref.dllFuncs.GL_SetRenderMode( kRenderTransTexture );
		ref.dllFuncs.Color4ub( sf->fader, sf->fadeg, sf->fadeb, alpha );
	}
	else if( Host_IsQuakeCompatible( ))
	{
		// Quake Wrapper and Quake Remake use FFADE_MODULATE for item pickups
		// so hack the check here
		ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
		ref.dllFuncs.Color4ub( sf->fader, sf->fadeg, sf->fadeb, alpha );
	}
	else
	{
		ref.dllFuncs.GL_SetRenderMode( kRenderScreenFadeModulate );

		ref.dllFuncs.Color4ub(
			(uint16_t)( sf->fader * alpha + ( 255 - alpha ) * 255 ) >> 8,
			(uint16_t)( sf->fadeg * alpha + ( 255 - alpha ) * 255 ) >> 8,
			(uint16_t)( sf->fadeb * alpha + ( 255 - alpha ) * 255 ) >> 8,
			255 );
	}

	ref.dllFuncs.R_DrawStretchPic( 0, 0, refState.width, refState.height, 0, 0, 1, 1,
		R_GetBuiltinTexture( REF_WHITE_TEXTURE ));
	ref.dllFuncs.Color4ub( 255, 255, 255, 255 );
}

/*
====================
CL_InitTitles

parse all messages that declared in titles.txt
and hold them into permament memory pool
====================
*/
static void CL_InitTitles( const char *filename )
{
	// clear out any old data that's sitting around.
#if XASH_GAMECUBE
	CL_GCHudTextClear(); /* queued titles point into clgame.titles */
#endif
	Mem_Free( clgame.titles );

	clgame.titles = NULL;
	clgame.numTitles = 0;

	fs_offset_t fileSize = 0;
	char *pMemFile = (char *)FS_LoadFile( filename, &fileSize, false );
	if( !pMemFile )
		return;

	clgame.titles = CL_TextMessageParse( clgame.mempool, pMemFile, fileSize, &clgame.numTitles );
	Mem_Free( pMemFile );
}

/*
====================
CL_HudMessage

Template to show hud messages
====================
*/
void CL_HudMessage( const char *pMessage )
{
	if( COM_StringEmptyOrNULL( pMessage ))
		return;

	CL_DispatchUserMessage( "HudText", Q_strlen( pMessage ) + 1, (void *)pMessage );
}

/*
====================
CL_ParseTextMessage

Parse TE_TEXTMESSAGE
====================
*/
void CL_ParseTextMessage( sizebuf_t *msg )
{
	static int		msgindex = 0;

	// read channel ( 0 - auto)
	int channel = MSG_ReadByte( msg );

	if( channel <= 0 || channel > ( MAX_TEXTCHANNELS - 1 ))
	{
		channel = msgindex;
		msgindex = (msgindex + 1) & (MAX_TEXTCHANNELS - 1);
	}

	// grab message channel
	client_textmessage_t *text = &cl_textmessage[channel];

	text->x = (float)(MSG_ReadShort( msg ) / 8192.0f);
	text->y = (float)(MSG_ReadShort( msg ) / 8192.0f);
	text->effect = MSG_ReadByte( msg );
	text->r1 = MSG_ReadByte( msg );
	text->g1 = MSG_ReadByte( msg );
	text->b1 = MSG_ReadByte( msg );
	text->a1 = MSG_ReadByte( msg );
	text->r2 = MSG_ReadByte( msg );
	text->g2 = MSG_ReadByte( msg );
	text->b2 = MSG_ReadByte( msg );
	text->a2 = MSG_ReadByte( msg );
	text->fadein = (float)(MSG_ReadWord( msg ) / 256.0f );
	text->fadeout = (float)(MSG_ReadWord( msg ) / 256.0f );
	text->holdtime = (float)(MSG_ReadWord( msg ) / 256.0f );

	if( text->effect == 2 )
		text->fxtime = (float)(MSG_ReadWord( msg ) / 256.0f );
	else text->fxtime = 0.0f;

	// to prevent grab too long messages
	Q_strncpy( (char *)text->pMessage, MSG_ReadString( msg ), 2048 );

	CL_HudMessage( text->pName );
}

/*
====================
CL_GetMaxlients

Render callback for studio models
====================
*/
int GAME_EXPORT CL_GetMaxClients( void )
{
	return cl.maxclients;
}

/*
====================
CL_SoundFromIndex

return soundname from index
====================
*/
static const char *CL_SoundFromIndex( int index )
{
	// make sure what we in-bounds
	index = bound( 0, index, MAX_SOUNDS );
	int hSound = cl.sound_index[index];

	if( !hSound )
	{
		Con_DPrintf( S_ERROR "%s: invalid sound index %i\n", __func__, index );
		return NULL;
	}

	sfx_t *sfx = S_GetSfxByHandle( hSound );
	if( !sfx )
	{
		Con_DPrintf( S_ERROR "%s: bad sfx for index %i\n", __func__, index );
		return NULL;
	}

	return sfx->name;
}

/*
================
CL_EnableScissor

enable scissor test
================
*/
void CL_EnableScissor( scissor_state_t *scissor, int x, int y, int width, int height )
{
	scissor->x = x;
	scissor->y = y;
	scissor->width = width;
	scissor->height = height;
	scissor->test = true;
}

/*
================
CL_DisableScissor

disable scissor test
================
*/
void CL_DisableScissor( scissor_state_t *scissor )
{
	scissor->test = false;
}

/*
================
CL_Scissor

perform common scissor test
================
*/
qboolean CL_Scissor( const scissor_state_t *scissor, float *x, float *y, float *width, float *height, float *u0, float *v0, float *u1, float *v1 )
{
	if( !scissor->test )
		return true;

	// clip sub rect to sprite
	if( *width == 0 || *height == 0 )
		return false;

	if( *x + *width <= scissor->x )
		return false;
	if( *x >= scissor->x + scissor->width )
		return false;
	if( *y + *height <= scissor->y )
		return false;
	if( *y >= scissor->y + scissor->height )
		return false;

	float dudx = (*u1 - *u0) / *width;
	float dvdy = (*v1 - *v0) / *height;

	if( *x < scissor->x )
	{
		*u0 += (scissor->x - *x) * dudx;
		*width -= scissor->x - *x;
		*x = scissor->x;
	}

	if( *x + *width > scissor->x + scissor->width )
	{
		*u1 -= (*x + *width - (scissor->x + scissor->width)) * dudx;
		*width = scissor->x + scissor->width - *x;
	}

	if( *y < scissor->y )
	{
		*v0 += (scissor->y - *y) * dvdy;
		*height -= scissor->y - *y;
		*y = scissor->y;
	}

	if( *y + *height > scissor->y + scissor->height )
	{
		*v1 -= (*y + *height - (scissor->y + scissor->height)) * dvdy;
		*height = scissor->y + scissor->height - *y;
	}
	return true;
}

/*
=========
SPR_EnableScissor

=========
*/
static void GAME_EXPORT SPR_EnableScissor( int x, int y, int width, int height )
{
	// check bounds
	x = bound( 0, x, clgame.scrInfo.iWidth );
	y = bound( 0, y, clgame.scrInfo.iHeight );
	width = bound( 0, width, clgame.scrInfo.iWidth - x );
	height = bound( 0, height, clgame.scrInfo.iHeight - y );

	CL_EnableScissor( &clgame.ds.scissor, x, y, width, height );
}

/*
=========
SPR_DisableScissor

=========
*/
static void GAME_EXPORT SPR_DisableScissor( void )
{
	CL_DisableScissor( &clgame.ds.scissor );
}

/*
====================
CL_DrawCrosshair

Render crosshair
====================
*/
static void CL_DrawCrosshair( void )
{
	int	x, y, width, height, vw, vh;
	float xscale, yscale;

	if( !clgame.ds.pCrosshair || !cl_crosshair.value )
		return;

	// any camera on or client is died
	if( cl.local.health <= 0 || cl.viewentity != ( cl.playernum + 1 ))
		return;

	// get crosshair dimension
	width = clgame.ds.rcCrosshair.right - clgame.ds.rcCrosshair.left;
	height = clgame.ds.rcCrosshair.bottom - clgame.ds.rcCrosshair.top;

	vw = clgame.viewport[2];
	vh = clgame.viewport[3];
	x = clgame.viewport[0] + ( vw >> 1 );
	y = clgame.viewport[1] + ( vh >> 1 );
#if XASH_GAMECUBE
	/* The GameCube world presents set up the view without V_SetRefParams'
	 * viewport (left zero): the view is the whole screen. */
	if( clgame.viewport[2] <= 0 || clgame.viewport[3] <= 0 )
	{
		vw = refState.width;
		vh = refState.height;
		x = vw >> 1;
		y = vh >> 1;
	}
#endif

	// g-cont - cl.crosshairangle is the autoaim angle.
	// if we're not using autoaim, just draw in the middle of the screen
	if( !VectorIsNull( cl.crosshairangle ))
	{
		vec3_t	angles;
		vec3_t	forward;
		vec3_t	point, screen;

		VectorAdd( refState.viewangles, cl.crosshairangle, angles );
		AngleVectors( angles, forward, NULL, NULL );
		VectorAdd( refState.vieworg, forward, point );
		ref.dllFuncs.WorldToScreen( point, screen );

		x += ( vw >> 1 ) * screen[0] + 0.5f;
		y += ( vh >> 1 ) * screen[1] + 0.5f;
	}

	// back to logical sizes
	xscale = (float)clgame.scrInfo.iWidth / refState.width;
	yscale = (float)clgame.scrInfo.iHeight / refState.height;

	x *= xscale;
	y *= yscale;

	// move at center the screen
	x -= 0.5f * width;
	y -= 0.5f * height;

	clgame.ds.pSprite = clgame.ds.pCrosshair;
	Vector4Copy( clgame.ds.rgbaCrosshair, clgame.ds.spriteColor );

	pfnSPR_DrawHoles( 0, x, y, &clgame.ds.rcCrosshair );
}

/*
=============
CL_DrawLoading

draw loading progress bar
=============
*/
static void CL_DrawLoadingOrPaused( int tex )
{
	float	x, y, width, height;
	int iWidth, iHeight;

#if XASH_GAMECUBE
	if( tex <= 0 )
		return;
#endif

	R_GetTextureParms( &iWidth, &iHeight, tex );
	x = ( clgame.scrInfo.iWidth - iWidth ) / 2.0f;
	y = ( clgame.scrInfo.iHeight - iHeight ) / 2.0f;
	width = iWidth;
	height = iHeight;

	SPR_AdjustSize( &x, &y, &width, &height );
	ref.dllFuncs.Color4ub( 255, 255, 255, 255 );
	ref.dllFuncs.GL_SetRenderMode( kRenderTransTexture );
	ref.dllFuncs.R_DrawStretchPic( x, y, width, height, 0, 0, 1, 1, tex );
}

#if XASH_GAMECUBE
/* Engine callbacks the client HUD makes during the first traced Redraw are
 * logged (bounded) and each one names the watchdog stage, so a stall inside
 * HUD_Redraw shows the last engine call the client made. */
static int gc_hud_call_trace;
#define GC_HUD_CALL( fmt, ... ) \
	do { \
		GC_WatchdogStage( __func__ ); \
		if( gc_hud_call_trace > 0 ) \
		{ \
			gc_hud_call_trace--; \
			Con_Reportf( "Xash3D GameCube: HUD call " fmt "\n", ##__VA_ARGS__ ); \
		} \
	} while( 0 )
#else
#define GC_HUD_CALL( fmt, ... ) ((void)0)
#endif

#if XASH_GAMECUBE
/* A sprite as the view model (the Pearl Harbor AA gun's sprites/ph_m2_fp.spr,
 * src/dod_airraid.cpp): DoD has no first-person M2 and no studio compiler is
 * at hand, so the gunner's view is a card cut from the M2 capture, drawn at
 * the bottom of the screen under the HUD. The studio view-model pass skips
 * non-studio models, so nothing else draws it. */
static void CL_GCDrawSpriteViewModel( void )
{
	model_t *vm;
	model_t *saved;
	int w = 0, h = 0;
	float dw, dh;
	byte color[4];

	if( cl.intermission || cl.local.health <= 0 || cl.local.viewmodel <= 0 )
		return;
	vm = CL_ModelHandle( cl.local.viewmodel );
	if( !vm || vm->type != mod_sprite )
		return;
	R_GetSpriteParms( &w, &h, NULL, 0, vm );
	if( w <= 0 || h <= 0 )
		return;
	/* bottom on the screen edge, top (the muzzle) at the crosshair */
	dh = clgame.scrInfo.iHeight * 0.5f;
	dw = dh * (float)w / (float)h;
	saved = clgame.ds.pSprite;
	memcpy( color, clgame.ds.spriteColor, sizeof( color ));
	clgame.ds.pSprite = vm;
	clgame.ds.spriteColor[0] = clgame.ds.spriteColor[1] = clgame.ds.spriteColor[2] = clgame.ds.spriteColor[3] = 255;
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAlpha );
	SPR_DrawGeneric( 0, ( clgame.scrInfo.iWidth - dw ) * 0.5f, clgame.scrInfo.iHeight - dh, dw, dh, NULL );
	ref.dllFuncs.GL_SetRenderMode( kRenderNormal );
	clgame.ds.pSprite = saved;
	memcpy( clgame.ds.spriteColor, color, sizeof( color ));
}
#endif

void CL_DrawHUD( int state )
{
	/* cinematic shot: frame stamp always, HUD only when cine_hud is set */
	if( state == CL_ACTIVE && CL_CineActive( ))
	{
		CL_CineDraw2D();
		if( CL_CineHideHUD( ))
			return;
	}
#if XASH_GAMECUBE
	/* gc_hud_off 1 (console or listenserver.cfg): draw no client HUD at all, for clean spectator and
	 * capture footage. The cvar is looked up by name each frame so a value set before any
	 * registration still counts. */
	if( state == CL_ACTIVE )
	{
		static convar_t *gc_hud_off;

		if( !gc_hud_off )
			gc_hud_off = Cvar_FindVar( "gc_hud_off" );
		if( gc_hud_off && gc_hud_off->value != 0.0f )
			return;
	}
#endif
	if( state == CL_ACTIVE && !cl.video_prepped )
		state = CL_LOADING;

	if( state == CL_ACTIVE && cl.paused )
		state = CL_PAUSED;

#if XASH_GAMECUBE
	static int hud_trace;
	const qboolean trace = state == CL_ACTIVE && hud_trace < 3;

	if( trace )
		hud_trace++;
#define CL_HUD_TRACE( step ) \
	do { if( trace ) Con_Reportf( "Xash3D GameCube: HUD %d %s\n", hud_trace, step ); } while( 0 )
#else
#define CL_HUD_TRACE( step ) ((void)0)
#endif

	/* The menu route reached a live frame with no client progs loaded and
	 * jumped to a NULL pfnRedraw (ISI at 0). Degrade to engine-only HUD. */
	if(( state == CL_ACTIVE || state == CL_PAUSED ) && !clgame.dllFuncs.pfnRedraw )
	{
		static qboolean missing_logged;

		if( !missing_logged )
		{
			missing_logged = true;
			Con_Reportf( S_ERROR "%s: client HUD_Redraw missing (client progs not loaded, hInstance=%p)\n",
				__func__, clgame.hInstance );
		}
		if( !cl.intermission )
			CL_DrawScreenFade();
		CL_DrawCrosshair();
		CL_DrawCenterPrint();
		return;
	}

	switch( state )
	{
	case CL_ACTIVE:
	{
		if( !cl.intermission )
			CL_DrawScreenFade ();
		CL_HUD_TRACE( "fade done" );
#if XASH_GAMECUBE
		CL_GCDrawSpriteViewModel();
#endif
		CL_DrawCrosshair ();
		CL_HUD_TRACE( "crosshair done" );
		CL_DrawCenterPrint ();
		CL_HUD_TRACE( "centerprint done" );
#if XASH_GAMECUBE
		/* c5a1: 200 Con_Reportf HUD traces left EXI flooded so PresentBuffer
		 * never returned after Flipper CopyDisp (probes 092416/093008).
		 * WorldDL listen play: even a few dozen after present n=3 hung the
		 * next Host_Frame (ava-hl1move-9 — silence after ClientFrame step=1). */
		if( trace )
		{
			if( Sys_CheckParm( "-gcfullphysics" )
				|| ( Sys_CheckParm( "-gcworldrender" )
					&& Sys_CheckParm( "-gcplayerinput" )) )
				gc_hud_call_trace = 0;
			else
				gc_hud_call_trace = 8;
		}
		GC_WatchdogMark( "client HUD Redraw" );
		CL_GCEnsureHudVidInit( "first HUD draw" );
		/* Once the client is really in the game (signon done, a few HUD
		 * frames run): messages sent earlier on this route can still be
		 * dropped on the way in. */
		if( gc_hud_fullupdate_pending && cls.state == ca_active && cls.signon == SIGNONS
			&& ++gc_hud_fullupdate_frames >= 10 && SV_GCForceClientHudUpdate( ))
		{
			gc_hud_fullupdate_pending = false;
			gc_hud_fullupdate_frames = 0;
		}
		gc_hud_spr_draws = 0;
#endif
		clgame.dllFuncs.pfnRedraw( cl.time, cl.intermission );
#if XASH_GAMECUBE
		{
			static int drawn_logged;

			/* Harness G506 (dolphin-probe-analyze.py): the client's HUD ran;
			 * a second line once it drew sprites (the HEV suit is on). */
			if( drawn_logged == 0 || ( drawn_logged == 1 && gc_hud_spr_draws > 0 ))
			{
				CL_GCLogHudSheetsOnce(); /* sheets first, so the log reads loaded -> drawn */
				Con_Reportf( "Xash3D GameCube: HUD sprites drawn n=%d screen=%dx%d\n",
					gc_hud_spr_draws, clgame.scrInfo.iWidth, clgame.scrInfo.iHeight );
				drawn_logged = gc_hud_spr_draws > 0 ? 2 : 1;
			}
		}
		gc_hud_call_trace = 0;
		/* env_message titles when the client has no HudText hook (the
		 * engine fallback in CL_ParseUserMessage queues them). */
		CL_GCHudTextDraw();
#endif
		CL_HUD_TRACE( "client Redraw done" );
		if( cl.intermission ) CL_DrawScreenFade ();
		break;
	}
	case CL_PAUSED:
		CL_DrawScreenFade ();
		CL_DrawCrosshair ();
		CL_DrawCenterPrint ();
		clgame.dllFuncs.pfnRedraw( cl.time, cl.intermission );
		if( showpause.value )
		{
			if( !cls.pauseIcon )
				cls.pauseIcon = SCR_LoadPauseIcon();
			CL_DrawLoadingOrPaused( Q_max( 0, cls.pauseIcon ));
		}
		break;
	case CL_LOADING:
		CL_DrawLoadingOrPaused( cls.loadingBar );
		break;
	case CL_CHANGELEVEL:
		if( cls.draw_changelevel )
		{
			CL_DrawLoadingOrPaused( cls.loadingBar );
			cls.draw_changelevel = false;
		}
		break;
	}
#undef CL_HUD_TRACE
}

static void CL_ClearUserMessage( char *pszName, int svc_num )
{
	for( int i = 0; i < MAX_USER_MESSAGES && clgame.msg[i].name[0]; i++ )
		if( ( clgame.msg[i].number == svc_num ) && Q_stricmp( clgame.msg[i].name, pszName ) )
			clgame.msg[i].number = 0;
}

void CL_LinkUserMessage( char *pszName, const int svc_num, int iSize )
{
	int	i;

	if( !pszName || !*pszName )
		Host_Error( "%s: bad message name\n", __func__ );

	if( svc_num <= svc_lastmsg )
		Host_Error( "%s: tried to hook a system message \"%s\"\n", __func__, svc_strings[svc_num] );

	// see if already hooked
	for( i = 0; i < MAX_USER_MESSAGES && clgame.msg[i].name[0]; i++ )
	{
		// NOTE: no check for DispatchFunc, check only name
		if( !Q_stricmp( clgame.msg[i].name, pszName ))
		{
			clgame.msg[i].number = svc_num;
			clgame.msg[i].size = iSize;
			CL_ClearUserMessage( pszName, svc_num );
			return;
		}
	}

	if( i == MAX_USER_MESSAGES )
	{
		Host_Error( "%s: MAX_USER_MESSAGES hit!\n", __func__ );
		return;
	}

	// register new message without DispatchFunc, so we should parse it properly
	Q_strncpy( clgame.msg[i].name, pszName, sizeof( clgame.msg[i].name ));
	clgame.msg[i].number = svc_num;
	clgame.msg[i].size = iSize;
	CL_ClearUserMessage( pszName, svc_num );
}

void CL_ClearWorld( void )
{
	if( clgame.entities ) // check if we have entities, legacy protocol support kinda breaks this logic
	{
		cl_entity_t *worldmodel = clgame.entities;

		worldmodel->curstate.modelindex = 1;	// world model
		worldmodel->curstate.solid = SOLID_BSP;
		worldmodel->curstate.movetype = MOVETYPE_PUSH;
		worldmodel->model = cl.worldmodel;
		worldmodel->index = 0;
	}

	world.max_recursion = 0;

	clgame.ds.cullMode = TRI_FRONT;
	clgame.numStatics = 0;
}

#if XASH_GAMECUBE
/* BSS client entity table (cl_entity_t is ~1.6 KiB each). Every entity dropped
 * from here is 1:1 libc heap on MEM1; build with -DGC_GCMAP_CLIENT_EDICTS=N once
 * the peak entity index of the target maps is known. Must match cl_parse.c. */
#ifndef GC_GCMAP_CLIENT_EDICTS
#define GC_GCMAP_CLIENT_EDICTS 460
#endif
#define GC_GCMAP_STATIC_CLIENT_EDICTS GC_GCMAP_CLIENT_EDICTS
static cl_entity_t gc_gcmap_bootstrap_entities[GC_GCMAP_STATIC_CLIENT_EDICTS];
static entity_state_t gc_gcmap_bootstrap_packet_entities[128];
static entity_state_t *cl_gc_arena_packet_entities; // per-map ring in the map arena
remap_info_t *gc_gcmap_bootstrap_remap_info[GC_GCMAP_STATIC_CLIENT_EDICTS + 1];

static qboolean CL_GameCubeUseStaticGcmapBootstrapEdicts( int maxclients )
{
	/* Heap Client Edicts (744 Kb at 460 ents) cannot fit MEM1 once a map is
	 * up, at any listen size: a 3-slot bot match hit mem FAIL with 380 Kb
	 * free (ceres fsb). The static table holds 460 ents whatever maxclients
	 * is, and cl_parse caps the map route to it, so nothing under-allocs;
	 * maps over 460 take the map-arena path first. */
	/* 16, not 8: the table does not depend on maxclients, and an 8-bot match is 9 clients (the heap table
	 * of 744 KB then fails: "mem FAIL Client Edicts Zone"). */
	if( maxclients > 16 || clgame.maxEntities > GC_GCMAP_STATIC_CLIENT_EDICTS )
		return false;

	if( GC_MapLoadMemoryOpt()
		|| Sys_CheckParm( "-gcmap" )
		|| Sys_CheckParm( "-gcconnect" )
		|| Sys_CheckParm( "-gclistenserver" ))
		return true;

	/* Retail read-only menu boots do not need heap-backed packet/entity tables
	 * before gameplay. Reuse the smoke bootstrap storage so the main menu can
	 * survive without SD-backed writable storage. */
	if( !GCube_HasWritableStorage() && !Sys_CheckParm( "-gcnewgame" ))
		return true;

	return false;
}
#endif

#if XASH_GAMECUBE
static int cl_gc_edict_capacity;	// entries in clgame.entities as allocated
static cl_entity_t *cl_gc_arena_entities;	// per-map table in the map arena
static remap_info_t **cl_gc_arena_remaps;

/* Maps over 460 entities (42 of HL1's campaign maps): put the whole client
 * table in the free map-arena tail, and the packet ring in the static
 * bootstrap block it no longer needs. Steps down if the tail is short,
 * logging what the map got; the server never sends past the table. */
static qboolean CL_GCArenaEdicts( int maxclients )
{
	const int want = clgame.maxEntities;
	int count;

	cl_gc_arena_entities = NULL;
	cl_gc_arena_remaps = NULL;
	/* Any listen size: the table lives in the map arena, not the heap. Was
	 * capped at 2 clients, so a 3-slot match (two bots and the player) fell
	 * through to a 744 KiB heap calloc that cannot fit (ceres fra). */
	if( !GC_MenuRunsServer() || maxclients > 8 || want <= GC_GCMAP_STATIC_CLIENT_EDICTS )
		return false;

	for( count = want; count > GC_GCMAP_STATIC_CLIENT_EDICTS; count -= 32 )
	{
		const size_t ent_bytes = ( sizeof( cl_entity_t ) * (size_t)count + 31u ) & ~(size_t)31u;
		const size_t remap_bytes = sizeof( remap_info_t * ) * ( (size_t)count + 1 );
		const size_t at = GC_MapArenaFind( ent_bytes + remap_bytes );
		byte *block = at == (size_t)-1 ? NULL
			: (byte *)GC_MapLoadBufferTailAlloc( at, ent_bytes + remap_bytes );

		if( !block )
			continue;
		memset( block, 0, ent_bytes + remap_bytes );
		cl_gc_arena_entities = (cl_entity_t *)block;
		cl_gc_arena_remaps = (remap_info_t **)( block + ent_bytes );
		break;
	}
	if( !cl_gc_arena_entities )
	{
		Con_Reportf( S_WARN "Xash3D GameCube: REDUCED client entities map=%s %d of %d (no arena room, arena_tail_left=%s)\n",
			clgame.mapname, GC_GCMAP_STATIC_CLIENT_EDICTS, want,
			Q_memprint( GC_MapArenaLargestGap()));
		clgame.maxEntities = GC_GCMAP_STATIC_CLIENT_EDICTS;
		return false;
	}
	clgame.maxEntities = count;
	clgame.entities = cl_gc_arena_entities;
	clgame.static_entities = NULL;
	clgame.numStatics = 0;

	/* The static block the table would have used holds the packet ring. */
	cls.num_client_entities = MAX_VISIBLE_PACKET * CL_UPDATE_BACKUP;
	while( sizeof( entity_state_t ) * (size_t)cls.num_client_entities > sizeof( gc_gcmap_bootstrap_entities ))
		cls.num_client_entities -= MAX_VISIBLE_PACKET;
	cls.packet_entities = (entity_state_t *)gc_gcmap_bootstrap_entities;
	memset( cls.packet_entities, 0, sizeof( entity_state_t ) * cls.num_client_entities );

	Con_Reportf( "Xash3D GameCube: %sclient entities map=%s %d of %d in map arena (%s), packet ring %d in static block, arena_tail_left=%s\n",
		count < want ? "Warning: REDUCED " : "", clgame.mapname, count, want,
		Q_memprint( sizeof( cl_entity_t ) * count ), cls.num_client_entities,
		Q_memprint( GC_MapArenaLargestGap()));
	return true;
}
#endif

#if XASH_GAMECUBE
/* The server is about to hand this map's arena to the next map's BSP: move
 * the client off it first (the transition hold still draws a few frames). */
void CL_GCLeaveMapArena( void )
{
	if( !cl_gc_arena_entities && !cl_gc_arena_packet_entities )
		return;
	if( clgame.entities && clgame.entities == cl_gc_arena_entities )
	{
		const int keep = Q_min( clgame.maxEntities, GC_GCMAP_STATIC_CLIENT_EDICTS );

		/* Remap entries are heap blocks listed in the arena: free them now. */
		if( clgame.remap_info == cl_gc_arena_remaps )
		{
			CL_ClearAllRemaps();
			clgame.maxRemapInfos = 0;
		}

		ref.dllFuncs.R_ProcessEntData( false, NULL, 0 );
		/* The static block held the packet ring; it takes the table back. */
		memcpy( gc_gcmap_bootstrap_entities, cl_gc_arena_entities, sizeof( cl_entity_t ) * keep );
		clgame.entities = gc_gcmap_bootstrap_entities;
		clgame.maxEntities = keep;
		cl_gc_edict_capacity = keep;
		ref.dllFuncs.R_ProcessEntData( true, clgame.entities, clgame.maxEntities );
	}
	cls.packet_entities = gc_gcmap_bootstrap_packet_entities;
	cls.num_client_entities = (int)ARRAYSIZE( gc_gcmap_bootstrap_packet_entities );
	cls.next_client_entities = 0;
	for( int i = 0; i < (int)ARRAYSIZE( cl.frames ); i++ )
	{
		cl.frames[i].num_entities = 0;
		cl.frames[i].first_entity = 0;
		cl.frames[i].valid = false;
	}
	cl.validsequence = 0;
	cl_gc_arena_entities = NULL;
	cl_gc_arena_remaps = NULL;
	cl_gc_arena_packet_entities = NULL;
	Con_Reportf( "Xash3D GameCube: client entity tables left the map arena (%d kept)\n", clgame.maxEntities );
}
#endif

void CL_InitEdicts( int maxclients )
{
	Assert( clgame.entities == NULL );

	if( !clgame.mempool ) return; // Host_Error without client
#if XASH_LOW_MEMORY != 2
	CL_UPDATE_BACKUP = ( maxclients <= 1 ) ? SINGLEPLAYER_BACKUP : MULTIPLAYER_BACKUP;
#endif
	cls.num_client_entities = CL_UPDATE_BACKUP * NUM_PACKET_ENTITIES;
#if XASH_GAMECUBE
	if( maxclients <= 8 )
		cls.num_client_entities = 128;
	Con_Reportf( "Xash3D GameCube: client edicts alloc request max=%d bytes=%u packet_entities=%d\n",
		clgame.maxEntities, (uint)( sizeof( cl_entity_t ) * clgame.maxEntities ),
		cls.num_client_entities );

	if( CL_GCArenaEdicts( maxclients ))
		goto init_remaps;
	if( CL_GameCubeUseStaticGcmapBootstrapEdicts( maxclients ))
	{
		memset( gc_gcmap_bootstrap_entities, 0, sizeof( gc_gcmap_bootstrap_entities ));
		memset( gc_gcmap_bootstrap_packet_entities, 0, sizeof( gc_gcmap_bootstrap_packet_entities ));
		cls.packet_entities = gc_gcmap_bootstrap_packet_entities;
		/* Retail sends up to 256 visible entities a frame. Hold CL_UPDATE_BACKUP
		 * frames of them in the map arena tail the World DL route leaves free
		 * (the server sized its own copy there first); the 128-entry static
		 * table could not even hold one frame of c1a2a. DoD matches too. */
#if XASH_DODGC_NETWORK
		/* A match hosted here: the server sized this ring with its own, so
		 * both hold the same count, and a second call for the same map
		 * (connect, then the map name arrives) gets the same ring back. */
		{
			extern entity_state_t *SV_GCLocalClientRing( int *entries );
			int entries = 0;
			entity_state_t *ring = SV_GCLocalClientRing( &entries );

			if( ring )
			{
				memset( ring, 0, sizeof( entity_state_t ) * (size_t)entries );
				cls.packet_entities = ring;
				cl_gc_arena_packet_entities = ring;
				cls.num_client_entities = entries;
				Con_Reportf( "Xash3D GameCube: client packet entities map=%s share the server block, %d entries\n",
					clgame.mapname, entries );
			}
		}
		if( !cl_gc_arena_packet_entities && !SV_Active( ))
#else
		if( GC_MenuRunsServer( ))
#endif
		{
			int frames;

			for( frames = CL_UPDATE_BACKUP; frames >= 2; frames-- )
			{
				const size_t bytes = sizeof( entity_state_t ) * (size_t)MAX_VISIBLE_PACKET * frames;
				const size_t at = GC_MapArenaFind( bytes );
				entity_state_t *ring = at == (size_t)-1 ? NULL
					: (entity_state_t *)GC_MapLoadBufferTailAlloc( at, bytes );

				if( !ring )
					continue;
				memset( ring, 0, bytes );
				cls.packet_entities = ring;
				cl_gc_arena_packet_entities = ring;
				cls.num_client_entities = MAX_VISIBLE_PACKET * frames;
				Con_Reportf( "Xash3D GameCube: %sclient packet entities map=%s visible=%d frames=%d/%d bytes=%s arena_tail_left=%s\n",
					frames < CL_UPDATE_BACKUP ? "Warning: REDUCED " : "", clgame.mapname, MAX_VISIBLE_PACKET,
					frames, CL_UPDATE_BACKUP, Q_memprint( bytes ),
					Q_memprint( GC_MapArenaLargestGap()));
				break;
			}
			if( !cl_gc_arena_packet_entities )
			{
				Con_Reportf( S_WARN "Xash3D GameCube: REDUCED client packet entities map=%s 128 entries (static fallback, arena_tail_left=%s)\n",
					clgame.mapname, Q_memprint( GC_MapArenaLargestGap()));
			}
		}
		clgame.entities = gc_gcmap_bootstrap_entities;
		clgame.static_entities = NULL;
		clgame.numStatics = 0;
		Con_Reportf( "Xash3D GameCube: MEM-003 bootstrap arena bytes=%u entities=%d packet_bytes=%u\n",
			(uint)sizeof( gc_gcmap_bootstrap_entities ), GC_GCMAP_STATIC_CLIENT_EDICTS,
			(uint)sizeof( gc_gcmap_bootstrap_packet_entities ));
		Con_Reportf( "Xash3D GameCube: client edicts using static gcmap bootstrap tables\n" );
		goto init_remaps;
	}
#endif
	cls.packet_entities = Mem_Realloc( clgame.mempool, cls.packet_entities, sizeof( entity_state_t ) * cls.num_client_entities );
	clgame.entities = Mem_Calloc( clgame.mempool, sizeof( cl_entity_t ) * clgame.maxEntities );
	clgame.static_entities = NULL; // will be initialized later
	clgame.numStatics = 0;

init_remaps:
	if(( clgame.maxRemapInfos - 1 ) != clgame.maxEntities )
	{
		CL_ClearAllRemaps (); // purge old remap info
		clgame.maxRemapInfos = clgame.maxEntities + 1;
#if XASH_GAMECUBE
		if( cl_gc_arena_remaps && clgame.entities == cl_gc_arena_entities )
			clgame.remap_info = cl_gc_arena_remaps;
		else if( CL_GameCubeUseStaticGcmapBootstrapEdicts( maxclients ))
		{
			memset( gc_gcmap_bootstrap_remap_info, 0, sizeof( gc_gcmap_bootstrap_remap_info ));
			clgame.remap_info = gc_gcmap_bootstrap_remap_info;
		}
		else
#endif
		clgame.remap_info = (remap_info_t **)Mem_Calloc( clgame.mempool, sizeof( remap_info_t* ) * clgame.maxRemapInfos );
	}

	ref.dllFuncs.R_ProcessEntData( true, clgame.entities, clgame.maxEntities );
#if XASH_GAMECUBE
	cl_gc_edict_capacity = clgame.entities ? clgame.maxEntities : 0;
#endif
}

#if XASH_GAMECUBE
/* Entities the current clgame.entities table really holds. */
int CL_GCEdictCapacity( void )
{
	return clgame.entities ? cl_gc_edict_capacity : 0;
}
#endif

void CL_FreeEdicts( void )
{
	ref.dllFuncs.R_ProcessEntData( false, NULL, 0 );

	if( clgame.entities )
#if XASH_GAMECUBE
	{
		if( clgame.entities != gc_gcmap_bootstrap_entities && clgame.entities != cl_gc_arena_entities )
			Mem_Free( clgame.entities );
		cl_gc_arena_entities = NULL;
	}
#else
		Mem_Free( clgame.entities );
#endif
	clgame.entities = NULL;

	if( clgame.static_entities )
		Mem_Free( clgame.static_entities );
	clgame.static_entities = NULL;

	if( cls.packet_entities )
#if XASH_GAMECUBE
	{
		/* Map-arena rings go with the arena itself. */
		if( cls.packet_entities != gc_gcmap_bootstrap_packet_entities
			&& cls.packet_entities != cl_gc_arena_packet_entities
			&& (void *)cls.packet_entities != (void *)gc_gcmap_bootstrap_entities )
			Z_Free( cls.packet_entities );
		cl_gc_arena_packet_entities = NULL;
	}
#else
		Z_Free( cls.packet_entities );
#endif

	cls.packet_entities = NULL;
	cls.num_client_entities = 0;
	cls.next_client_entities = 0;
	clgame.numStatics = 0;
}

void CL_ClearEdicts( void )
{
	if( clgame.entities != NULL )
		return;

	// in case we stopped with error
	clgame.maxEntities = 2;
	CL_InitEdicts( cl.maxclients );
}

/*
==================
CL_ClearSpriteTextures

free studio cache on change level
==================
*/
void CL_ClearSpriteTextures( void )
{
	for( int i = 1; i < MAX_CLIENT_SPRITES; i++ )
	{
		if( clgame.sprites[i].needload == NL_UNREFERENCED )
			continue;

		clgame.sprites[i].needload = NL_FREE_UNUSED;
	}
}

// it's a Valve default value for LoadMapSprite (probably must be power of two)
#define MAPSPRITE_SIZE	128

/*
====================
Mod_LoadMapSprite

Loading a bitmap image as sprite with multiple frames
as pieces of input image
====================
*/
static void Mod_LoadMapSprite( model_t *mod, const void *buffer, size_t size, qboolean *loaded )
{
	rgbdata_t *pix, temp = { 0 };
	char texname[128];
	int i, w, h;
	int xl, yl;
	int numframes;
	msprite_t *psprite;
	char poolname[MAX_VA_STRING];

	if( loaded ) *loaded = false;
	Q_snprintf( texname, sizeof( texname ), "#%s", mod->name );
	Image_SetForceFlags( IL_OVERVIEW );
	pix = FS_LoadImage( texname, buffer, size );
	Image_ClearForceFlags();
	if( !pix ) return; // bad image or something else

	mod->type = mod_sprite;

	if( pix->width % MAPSPRITE_SIZE )
		w = pix->width - ( pix->width % MAPSPRITE_SIZE );
	else w = pix->width;

	if( pix->height % MAPSPRITE_SIZE )
		h = pix->height - ( pix->height % MAPSPRITE_SIZE );
	else h = pix->height;

	if( w < MAPSPRITE_SIZE ) w = MAPSPRITE_SIZE;
	if( h < MAPSPRITE_SIZE ) h = MAPSPRITE_SIZE;

	// resample image if needed
	Image_Process( &pix, w, h, IMAGE_FORCE_RGBA|IMAGE_RESAMPLE, 0.0f );

	w = h = MAPSPRITE_SIZE;

	// check range
	if( w > pix->width ) w = pix->width;
	if( h > pix->height ) h = pix->height;

	// determine how many frames we needs
	numframes = (pix->width * pix->height) / (w * h);
	Q_snprintf( poolname, sizeof( poolname ), "^2%s^7", mod->name );
	mod->mempool = Mem_AllocPool( poolname );
	psprite = Mem_Calloc( mod->mempool, sizeof( msprite_t ) + ( numframes - 1 ) * sizeof( psprite->frames ));
	mod->cache.data = psprite;	// make link to extradata

	psprite->type = SPR_FWD_PARALLEL_ORIENTED;
	psprite->texFormat = SPR_ALPHTEST;
	psprite->numframes = mod->numframes = numframes;
	psprite->radius = sqrt(((w >> 1) * (w >> 1)) + ((h >> 1) * (h >> 1)));

	mod->mins[0] = mod->mins[1] = -w / 2;
	mod->maxs[0] = mod->maxs[1] = w / 2;
	mod->mins[2] = -h / 2;
	mod->maxs[2] = h / 2;

	// create a temporary pic
	temp.width = w;
	temp.height = h;
	temp.type = pix->type;
	temp.flags = pix->flags;
	temp.size = w * h * PFDesc[temp.type].bpp;
	temp.buffer = Mem_Malloc( mod->mempool, temp.size );
	temp.palette = NULL;

	// chop the image and upload into video memory
	for( i = xl = yl = 0; i < numframes; i++ )
	{
		mspriteframe_t *pspriteframe;
		int xh = xl + w, yh = yl + h, x, y, j;
		int linedelta = ( pix->width - w ) * 4;
		byte *src = pix->buffer + ( yl * pix->width + xl ) * 4;
		byte *dst = temp.buffer;

		// cut block from source
		for( y = yl; y < yh; y++ )
		{
			for( x = xl; x < xh; x++ )
				for( j = 0; j < 4; j++ )
					*dst++ = *src++;
			src += linedelta;
		}

		// build uinque frame name
		Q_snprintf( texname, sizeof( texname ), "#MAP/%s_%i%i.spr", mod->name, i / 10, i % 10 );

		psprite->frames[i].frameptr = Mem_Calloc( mod->mempool, sizeof( mspriteframe_t ));
		pspriteframe = psprite->frames[i].frameptr;
		pspriteframe->width = w;
		pspriteframe->height = h;
		pspriteframe->up = ( h >> 1 );
		pspriteframe->left = -( w >> 1 );
		pspriteframe->down = ( h >> 1 ) - h;
		pspriteframe->right = w + -( w >> 1 );
		pspriteframe->gl_texturenum = GL_LoadTextureInternal( texname, &temp, TF_IMAGE );

		xl += w;
		if( xl >= pix->width )
		{
			xl = 0;
			yl += h;
		}
	}

	FS_FreeImage( pix );
	Mem_Free( temp.buffer );
	if( loaded ) *loaded = true;
}

#if XASH_GAMECUBE
/* HUD sprite files are staged outside the heap (CL_LoadHudSprite). */
#define GC_HUD_SPR_BSS_BYTES (8 * 1024)
void *Image_GCAllocMdlDecode( size_t bytes );
qboolean Image_GCIsMdlDecode( const void *ptr );
void Image_GCReleaseMdlDecode( void );
static byte gc_hud_spr_bss[GC_HUD_SPR_BSS_BYTES] __attribute__((aligned( 32 )));
static qboolean gc_hud_spr_bss_busy;

static qboolean gc_hud_spr_staged_in_decode;
static void CL_GCReleaseHudSpriteBss( byte *buf );

static byte *CL_GCLoadHudSpriteBss( const char *path, fs_offset_t *sizeptr )
{
	file_t *f;
	fs_offset_t flen, total, got;
	byte *dst;

	if( sizeptr )
		*sizeptr = 0;
	if( !path || !path[0] || gc_hud_spr_bss_busy )
		return NULL;
	f = FS_Open( path, "rb", false );
	if( !f )
		return NULL;
	flen = FS_FileLength( f );
	if( flen < 44 )
	{
		FS_Close( f );
		return NULL;
	}
	if( flen <= (fs_offset_t)GC_HUD_SPR_BSS_BYTES )
		dst = gc_hud_spr_bss;
	else
	{
		/* Larger sheets (640hud1-6 65 KiB, 640_train 46 KiB) stage
		 * in the 128 KiB model-skin decode buffer: idle during HUD prepare
		 * (sprite frames never take the mdl decode path), and the file is
		 * released as soon as Mod_LoadSpriteModel has built its frames.
		 * On c0a0 the heap could not hold them and 3 of 5 sheets failed. */
		dst = (byte *)Image_GCAllocMdlDecode( (size_t)flen );
		gc_hud_spr_staged_in_decode = dst != NULL;
	}
	if( !dst )
	{
		FS_Close( f );
		return NULL;
	}
	total = 0;
	while( total < flen )
	{
		got = FS_Read( f, dst + total, flen - total );
		if( got <= 0 )
			break;
		total += got;
	}
	FS_Close( f );
	if( total != flen )
	{
		CL_GCReleaseHudSpriteBss( dst );
		return NULL;
	}
	if( dst == gc_hud_spr_bss )
		gc_hud_spr_bss_busy = true;
	if( sizeptr )
		*sizeptr = flen;
	Con_Reportf( "Xash3D GameCube: G290 HUD sprite %s read %s size=%s\n",
		dst == gc_hud_spr_bss ? "BSS" : "decode-buffer", path, Q_memprint( (size_t)flen ));
	return dst;
}

static void CL_GCReleaseHudSpriteBss( byte *buf )
{
	if( buf == gc_hud_spr_bss )
		gc_hud_spr_bss_busy = false;
	else if( gc_hud_spr_staged_in_decode && Image_GCIsMdlDecode( buf ))
	{
		gc_hud_spr_staged_in_decode = false;
		Image_GCReleaseMdlDecode();
	}
}

/* A HUD text list (hud.txt, weapon_*.txt) in the same staging buffers, with
 * a terminating NUL as FS_LoadFile gives. */
static byte *CL_GCLoadHudTextFile( const char *path )
{
	file_t *f;
	fs_offset_t flen, total = 0, got;
	byte *dst;

	if( !path || !path[0] || !( f = FS_Open( path, "rb", false )))
		return NULL;
	flen = FS_FileLength( f );
	if( flen < 1 )
	{
		FS_Close( f );
		return NULL;
	}
	if( flen < (fs_offset_t)GC_HUD_SPR_BSS_BYTES && !gc_hud_spr_bss_busy )
	{
		dst = gc_hud_spr_bss;
		gc_hud_spr_bss_busy = true;
	}
	else if(( dst = (byte *)Image_GCAllocMdlDecode( (size_t)flen + 1 )) != NULL )
		gc_hud_spr_staged_in_decode = true;
	else
	{
		FS_Close( f );
		return NULL;
	}
	while( total < flen && ( got = FS_Read( f, dst + total, flen - total )) > 0 )
		total += got;
	FS_Close( f );
	if( total != flen )
	{
		CL_GCReleaseHudSpriteBss( dst );
		return NULL;
	}
	dst[flen] = 0;
	return dst;
}

/*
 * An effect sprite whose file does not fit the free heap (DoD's
 * zerogxplode.spr: 24 frames of 128x64, 198 KiB, against ~90 KiB free in a
 * match) is read from disc a row at a time into a small copy whose frames are
 * already at the size the effect loader would shrink them to. The copy is a
 * valid sprite file, little-endian like the original; *prescale is the factor
 * the frames were shrunk by, so the loader can keep their drawn size.
 */
extern qboolean gc_sprite_effect_load;
extern int gc_sprite_fx_prescale;
extern byte *R_GCFxScratchAlloc( size_t bytes );
extern void R_GCFxScratchFree( void );
static byte *gc_fx_spr_scratch;

static void CL_GCFreeEffectSpriteShrunk( byte *buf )
{
	if( buf == gc_fx_spr_scratch )
	{
		gc_fx_spr_scratch = NULL;
		R_GCFxScratchFree();
	}
	else
		free( buf );
}

static byte *CL_GCLoadEffectSpriteShrunk( const char *path, fs_offset_t *sizeptr, int *prescale )
{
	dsprite_hl_t hdr;
	dframetype_t ftype;
	dspriteframe_t fr;
	byte row[1024];
	file_t *f;
	byte *out = NULL, *o;
	short numi_le;
	int numi, numframes, i, x, y, w, h, cap, fac = 1;
	int maxw = 0, maxh = 0, minw = 0x7fffffff, minh = 0x7fffffff;
	size_t head, pixels = 0, out_bytes;

	f = FS_Open( path, "rb", false );
	if( !f )
		return NULL;
	if( FS_Read( f, &hdr, sizeof( hdr )) != (fs_offset_t)sizeof( hdr )
		|| FS_Read( f, &numi_le, sizeof( numi_le )) != (fs_offset_t)sizeof( numi_le )
		|| LittleLong( hdr.version ) != SPRITE_VERSION_HL )
		goto fail;
	numi = LittleShort( numi_le );
	numframes = LittleLong( hdr.numframes );
	if( numi < 1 || numi > 256 || numframes < 1 || numframes > 256 )
		goto fail;
	head = sizeof( hdr ) + sizeof( numi_le ) + (size_t)numi * 3;

	FS_Seek( f, (fs_offset_t)head, SEEK_SET );
	for( i = 0; i < numframes; i++ )
	{
		if( FS_Read( f, &ftype, sizeof( ftype )) != (fs_offset_t)sizeof( ftype )
			|| FS_Read( f, &fr, sizeof( fr )) != (fs_offset_t)sizeof( fr )
			|| LittleLong( ftype.type ) != FRAME_SINGLE )
			goto fail;
		w = LittleLong( fr.width );
		h = LittleLong( fr.height );
		if( w < 1 || h < 1 || w > (int)sizeof( row ) || h > 1024 )
			goto fail;
		if( w > maxw ) maxw = w;
		if( h > maxh ) maxh = h;
		if( w < minw ) minw = w;
		if( h < minh ) minh = h;
		pixels += (size_t)w * h;
		FS_Seek( f, (fs_offset_t)w * h, SEEK_CUR );
	}
	/* the rule of Mod_SpriteLoadFrame (cl_sprite.c) */
	cap = ( numframes <= 4 || LittleLong( hdr.texFormat ) != SPR_INDEXALPHA ) ? 64 : 32;
	while( maxw / ( fac * 2 ) >= 1 && maxh / ( fac * 2 ) >= 1 && ( maxw / fac > cap || maxh / fac > cap ))
		fac *= 2;
	if( fac < 2 || minw < fac || minh < fac )
		goto fail;

	out_bytes = head + (size_t)numframes * ( sizeof( ftype ) + sizeof( fr )) + pixels / ( (size_t)fac * fac );
	/* The copy goes to the free end of the renderer's effect block: 50 KiB
	 * in one piece is more than the fragmented heap of a match gives. If
	 * the block is short too, a smaller copy from the heap. */
	out = R_GCFxScratchAlloc( out_bytes );
	gc_fx_spr_scratch = out;
	if( !out )
		out = (byte *)malloc( out_bytes );
	while( !out && fac < 16 && minw >= fac * 2 && minh >= fac * 2 )
	{
		fac *= 2;
		out_bytes = head + (size_t)numframes * ( sizeof( ftype ) + sizeof( fr )) + pixels / ( (size_t)fac * fac );
		out = (byte *)malloc( out_bytes );
	}
	if( !out )
		goto fail;
	FS_Seek( f, 0, SEEK_SET );
	if( FS_Read( f, out, (fs_offset_t)head ) != (fs_offset_t)head )
		goto fail;
	o = out + head;
	for( i = 0; i < numframes; i++ )
	{
		if( FS_Read( f, &ftype, sizeof( ftype )) != (fs_offset_t)sizeof( ftype )
			|| FS_Read( f, &fr, sizeof( fr )) != (fs_offset_t)sizeof( fr ))
			goto fail;
		w = LittleLong( fr.width );
		h = LittleLong( fr.height );
		fr.width = LittleLong( w / fac );
		fr.height = LittleLong( h / fac );
		memcpy( o, &ftype, sizeof( ftype ));
		o += sizeof( ftype );
		memcpy( o, &fr, sizeof( fr ));
		o += sizeof( fr );
		for( y = 0; y < h / fac; y++ )
		{
			if( FS_Read( f, row, w ) != w )
				goto fail;
			for( x = 0; x < w / fac; x++ )
				*o++ = row[x * fac];
			FS_Seek( f, (fs_offset_t)( fac - 1 ) * w, SEEK_CUR );
		}
		FS_Seek( f, (fs_offset_t)( h % fac ) * w, SEEK_CUR );
	}
	FS_Close( f );
	if( (size_t)( o - out ) > out_bytes )
		Host_Error( "%s: %s overran its copy\n", __func__, path );
	*sizeptr = (fs_offset_t)( o - out );
	*prescale = fac;
	Con_Reportf( "Xash3D GameCube: effect sprite %s read shrunk by %d from disc (%d frames, copy %s)\n",
		path, fac, numframes, Q_memprint( (size_t)( o - out )));
	return out;
fail:
	FS_Close( f );
	if( out )
		CL_GCFreeEffectSpriteShrunk( out );
	return NULL;
}
#endif

/*
=============
CL_LoadHudSprite

upload sprite frames
=============
*/
static qboolean CL_LoadHudSprite( const char *szSpriteName, model_t *m_pSprite, uint type, uint texFlags )
{
	qboolean	loaded;

	Assert( m_pSprite != NULL );

	Q_strncpy( m_pSprite->name, szSpriteName, sizeof( m_pSprite->name ));

	// it's hud sprite, make difference names to prevent free shared textures
	if( type == SPR_CLIENT || type == SPR_HUDSPRITE )
		SetBits( m_pSprite->flags, MODEL_CLIENT );

	m_pSprite->numtexinfo = texFlags; // store texFlags for renderer into numtexinfo

#if XASH_GAMECUBE
	/* HUD sheets can be false-miss-cached after earlier ISO9660 probes
	 * (hud.txt / VidInit). Clear once before the exists check. */
	{
		const char *loadname = szSpriteName;

		if( !FS_FileExists( loadname, false ))
			FS_ClearFindMissCache();

		if( !FS_FileExists( loadname, false ))
		{
			if( cls.state != ca_active && cl.maxclients > 1 )
			{
				CL_AddClientResource( szSpriteName, t_model );
				m_pSprite->needload = NL_NEEDS_LOADED;
				return true;
			}
			else
			{
				Con_Reportf( S_ERROR "Could not load HUD sprite %s\n", szSpriteName );
				Mod_FreeModel( m_pSprite );
				return false;
			}
		}

		{
			fs_offset_t size;
			byte *buf = NULL;
			qboolean used_sys = false;

			/*
			 * HUD sheets (hud.txt / weapon_*.txt, 640hud* up to 65 KiB) are
			 * staged in static buffers, never the heap: an 8 KiB BSS block,
			 * else the 128 KiB model-skin decode buffer. The frame loader
			 * keeps big sheets in ARAM (hud_hires.c) and the file is
			 * released as soon as the frames are built.
			 */
			if( type == SPR_HUDSPRITE || type == SPR_CLIENT )
			{
				Image_GCPurgeDecodeScratch();
				buf = CL_GCLoadHudSpriteBss( loadname, &size );
			/* An effect sprite larger than the 128 KiB staging buffer (puff and smoke sprites, 190-215 KiB) never fits
			 * as a whole file: the pool request below fails (a "mem FAIL FileSystem Pool" line and a texture-mip trim
			 * on every map that loads one) and the streaming shrink at the end of the ladder is what serves it.
			 * Take the shrink first for those. */
			/* Also when the whole file would not fit the free heap with a margin (a 96 px film fireball,
			 * 82 KiB, against 56 KiB free on dod_merderet): its frames are shrunk on load anyway. */
			if( buf == NULL && gc_sprite_effect_load && type == SPR_CLIENT && GC_MapLoadMemoryOpt()
				&& ( FS_FileSize( loadname, false ) > (fs_offset_t)( 128 * 1024 )
				|| (size_t)FS_FileSize( loadname, false ) + 32 * 1024 > GC_MemHeapFreeBytes( )))
			{
				buf = CL_GCLoadEffectSpriteShrunk( loadname, &size, &gc_sprite_fx_prescale );
				used_sys = buf != NULL;
			}
			}
			if( buf == NULL )
				buf = FS_LoadFile( loadname, &size, false );
			if( buf == NULL && ( type == SPR_HUDSPRITE || type == SPR_CLIENT ))
			{
				buf = FS_LoadFileMalloc( loadname, &size, false );
				used_sys = buf != NULL;
			}
			if( buf == NULL && gc_sprite_effect_load && type == SPR_CLIENT )
			{
				buf = CL_GCLoadEffectSpriteShrunk( loadname, &size, &gc_sprite_fx_prescale );
				used_sys = buf != NULL;
			}
			if( buf == NULL )
			{
				return false;
			}

			if( type == SPR_MAPSPRITE )
				Mod_LoadMapSprite( m_pSprite, buf, size, &loaded );
			else
			{
				Mod_LoadSpriteModel( m_pSprite, buf, size, &loaded );
				ref.dllFuncs.Mod_ProcessRenderData( m_pSprite, true, buf, size );
			}

			gc_sprite_fx_prescale = 1;
			if( gc_fx_spr_scratch && buf == gc_fx_spr_scratch )
				CL_GCFreeEffectSpriteShrunk( buf );
			else if( buf == gc_hud_spr_bss || Image_GCIsMdlDecode( buf ))
				CL_GCReleaseHudSpriteBss( buf );
			else if( used_sys )
				free( buf );
			else
				Mem_Free( buf );

			if( !loaded )
			{
				Mod_FreeModel( m_pSprite );
				return false;
			}

			m_pSprite->needload = NL_PRESENT;
			return true;
		}
	}
#else
	if( !FS_FileExists( szSpriteName, false ) )
	{
		if( cls.state != ca_active && cl.maxclients > 1 )
		{
			// trying to download sprite from server
			CL_AddClientResource( szSpriteName, t_model );
			m_pSprite->needload = NL_NEEDS_LOADED;
			return true;
		}
		else
		{
			Con_Reportf( S_ERROR "Could not load HUD sprite %s\n", szSpriteName );
			Mod_FreeModel( m_pSprite );
			return false;
		}
	}

	fs_offset_t size;
	byte *buf = FS_LoadFile( szSpriteName, &size, false );
	if( buf == NULL )
		return false;

	if( type == SPR_MAPSPRITE )
		Mod_LoadMapSprite( m_pSprite, buf, size, &loaded );
	else
	{
		Mod_LoadSpriteModel( m_pSprite, buf, size, &loaded );
		ref.dllFuncs.Mod_ProcessRenderData( m_pSprite, true, buf, size );
	}

	Mem_Free( buf );

	if( !loaded )
	{
		Mod_FreeModel( m_pSprite );
		return false;
	}

	m_pSprite->needload = NL_PRESENT;

	return true;
#endif
}

/*
=============
CL_LoadSpriteModel

some sprite models is exist only at client: HUD sprites,
tent sprites or overview images
=============
*/
#if XASH_GAMECUBE
static model_t *CL_LoadSpriteModelSlow( const char *name, uint type, uint texFlags );
#endif
static model_t *CL_LoadSpriteModel( const char *filename, uint type, uint texFlags )
{
	char	name[MAX_QPATH];
	model_t	*mod;
	int	i;

	if( COM_StringEmptyOrNULL( filename ))
	{
		Con_Reportf( S_ERROR "%s: bad name!\n", __func__ );
		return NULL;
	}

	Q_strncpy( name, filename, sizeof( name ));
	COM_FixSlashes( name );
#if XASH_GAMECUBE
	/* Older game code asks for lean 320 HUD sheets that no disc carries.
	 * Use the retail 640 sheet the disc does carry. */
	{
		static const char *const lean[][2] = {
			{ "sprites/gc_320hud2.spr", "sprites/640hud2.spr" },
			{ "sprites/320_pain.spr", "sprites/640_pain.spr" },
			{ "sprites/320_train.spr", "sprites/640_train.spr" },
		};
		int k;

		for( k = 0; k < (int)( sizeof( lean ) / sizeof( lean[0] )); k++ )
		{
			if( !Q_stricmp( name, lean[k][0] ) && !FS_FileExists( name, false ) && FS_FileExists( lean[k][1], false ))
			{
				Con_Reportf( "Xash3D GameCube: HUD sheet %s -> %s\n", name, lean[k][1] );
				Q_strncpy( name, lean[k][1], sizeof( name ));
				break;
			}
		}
	}
#endif

#if XASH_GAMECUBE
	/* The client HUD asks for the same eight sprites every frame. Each ask
	 * walked the whole sprite table comparing names, and one that is not on
	 * the disc went on to look for its file again: 0.93 ms a frame on the
	 * Lost Coast ride. Remember the last answers; a found sprite is checked
	 * against its slot, a missing one is asked for again after five seconds. */
	{
		static struct { char name[MAX_QPATH]; model_t *mod; uint until; } memo[16];
		static uint memo_next;
		const uint now = (uint)host.framecount;
		int m;

		for( m = 0; m < 16; m++ )
		{
			if( memo[m].name[0] != name[0] || Q_stricmp( memo[m].name, name ))
				continue;
			if( memo[m].mod )
			{
				mod = memo[m].mod;
				if( mod->needload != NL_UNREFERENCED && mod->needload != NL_NEEDS_LOADED
					&& !Q_stricmp( mod->name, name ))
				{
					mod->needload = NL_PRESENT;
					return mod;
				}
			}
			else if( now < memo[m].until )
				return NULL;
			memo[m].name[0] = 0;
			break;
		}
		mod = CL_LoadSpriteModelSlow( name, type, texFlags );
		m = (int)( memo_next++ & 15u );
		Q_strncpy( memo[m].name, name, sizeof( memo[m].name ));
		memo[m].mod = mod;
		memo[m].until = now + 300u;
		return mod;
	}
}

static model_t *CL_LoadSpriteModelSlow( const char *name, uint type, uint texFlags )
{
	model_t	*mod;
	int	i;
#endif

	for( i = 0, mod = clgame.sprites; i < MAX_CLIENT_SPRITES; i++, mod++ )
	{
		if( !Q_stricmp( mod->name, name ))
		{
			if( mod->needload == NL_NEEDS_LOADED )
			{
				if( CL_LoadHudSprite( name, mod, type, texFlags ))
					return mod;
			}

			// prolonge registration
			mod->needload = NL_PRESENT;
			return mod;
		}
	}

	// find a free model slot spot
	// use low indices only for HUD sprites
	// for GoldSrc bug compatibility
	int start = type == SPR_HUDSPRITE ? 0 : MAX_CLIENT_SPRITES / 2;

	for( i = 0, mod = &clgame.sprites[start]; i < MAX_CLIENT_SPRITES / 2; i++, mod++ )
	{
		if( mod->needload == NL_UNREFERENCED )
			break; // this is a valid spot
	}

	if( i == MAX_CLIENT_SPRITES / 2 )
	{
		Con_Printf( S_ERROR "MAX_CLIENT_SPRITES limit exceeded (%d)\n", MAX_CLIENT_SPRITES / 2 );
		return NULL;
	}

	// load new map sprite
	if( CL_LoadHudSprite( name, mod, type, texFlags ))
		return mod;
	return NULL;
}

/*
=============
CL_LoadClientSprite

load sprites for temp ents
=============
*/
model_t *CL_LoadClientSprite( const char *filename )
{
	return CL_LoadSpriteModel( filename, SPR_CLIENT, 0 );
}

#if XASH_GAMECUBE
/*
=============
CL_GCPreloadNewGameHudSprites

G320: the reactor's env_beam texture, while MEM1 still has a contiguous
block. The HUD sheets themselves are the client's (HUD_VidInit loads the 640
set of hud.txt; CL_GCEnsureHudVidInit), staged outside the heap and kept in
ARAM, so they need no early slot.
=============
*/
HSPRITE EXPORT pfnSPR_Load( const char *szPicName );

static void CL_GCPreloadEffectSheets( const char *when )
{
	HSPRITE handle;

	if( !( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmenuplaystart" ))
		|| !GC_MapLoadMemoryOpt())
		return;
	Image_GCPurgeDecodeScratch();
	FS_ClearFindMissCache();
	handle = pfnSPR_Load( "sprites/lgtning.spr" );
	Con_Reportf( "Xash3D GameCube: G320 effect sheet %s sprites/lgtning.spr handle=%d\n", when, (int)handle );
}

void CL_GCPreloadNewGameHudSprites( void )
{
	CL_GCPreloadEffectSheets( "preload" );
}

/* Count the loaded HUD sheets and crosshairs; print the G172-G174 markers
 * once, whenever the sheets are first found (VidInit or a later retry). */
void CL_GCLogHudSheetsOnce( void )
{
	static qboolean sheets_logged;
	int i, sheets = 0, cross = 0;

	if( sheets_logged )
		return;
	for( i = 0; i < MAX_CLIENT_SPRITES; i++ )
	{
		const model_t *mod = &clgame.sprites[i];

		if( mod->needload == NL_UNREFERENCED || !mod->name[0] )
			continue;
		if( !Q_strnicmp( mod->name, "sprites/640", 11 ) || !Q_strnicmp( mod->name, "sprites/320", 11 ))
			sheets++;
		else if( !Q_stricmp( mod->name, "sprites/crosshairs.spr" ))
			cross++;
	}
	if( sheets <= 0 )
		return;
	sheets_logged = true;
	/* Harness G172/G173/G174 (dolphin-probe-analyze.py, gates). */
	Con_Reportf( "Xash3D GameCube: G172 HUD sheets loaded real=%d\n", sheets );
	Con_Reportf( "Xash3D GameCube: G173 HUD 640 sheets real=%d\n", sheets );
	if( cross )
		Con_Reportf( "Xash3D GameCube: G174 HUD crosshairs real=%d\n", cross );
}

void CL_GCPreloadNewGameHudSpritesLate( void )
{
	CL_GCPreloadEffectSheets( "late" );
	CL_GCLogHudSheetsOnce();
}

/*
=============
CL_GCEnsureHudVidInit

The local map routes defer HUD_VidInit from serverdata to after the first
world presents (G327). Retail runs it at every serverdata, before any HUD
draw; the client's HUD elements index sprite tables VidInit fills. Run it
exactly once per map: at the deferred point, or at the latest before the
first HUD Redraw.
=============
*/
static qboolean gc_hud_vidinit_done;

void CL_GCHudVidInitReset( void )
{
	gc_hud_vidinit_done = false;
}

qboolean CL_GCEnsureHudVidInit( const char *why )
{
	int i, sheets = 0;
	size_t heap_before;

	if( gc_hud_vidinit_done )
		return true;
	if( !clgame.hInstance || !clgame.dllFuncs.pfnVidInit )
		return false;
	gc_hud_vidinit_done = true;
	gc_hud_fullupdate_pending = true;
	gc_hud_fullupdate_frames = 0;
	if( !cls.creditsFont.valid )
		SCR_LoadCreditsFont();
	Image_GCPurgeDecodeScratch();
	FS_ClearFindMissCache();
	heap_before = GC_MemHeapFreeBytes();
	clgame.dllFuncs.pfnVidInit();
	for( i = 0; i < MAX_CLIENT_SPRITES; i++ )
	{
		const model_t *mod = &clgame.sprites[i];

		if( mod->needload == NL_UNREFERENCED || !mod->name[0] )
			continue;
		if( !Q_strnicmp( mod->name, "sprites/640", 11 ) || !Q_strnicmp( mod->name, "sprites/320", 11 ))
			sheets++;
	}
	Con_Reportf( "Xash3D GameCube: HUD VidInit (%s) screen=%dx%d sheets=%d heap before=%s after=%s\n", why,
		clgame.scrInfo.iWidth, clgame.scrInfo.iHeight, sheets, Q_memprint( heap_before ),
		Q_memprint( GC_MemHeapFreeBytes( )));
	CL_GCLogHudSheetsOnce();
	return true;
}
#endif

/*
===============================================================================
	CGame Builtin Functions

===============================================================================
*/
/*
=========
pfnSPR_LoadExt

=========
*/
HSPRITE pfnSPR_LoadExt( const char *szPicName, uint texFlags )
{
	model_t *spr;

	GC_HUD_CALL( "SPR_LoadExt begin %s", szPicName ? szPicName : "(null)" );
	spr = CL_LoadSpriteModel( szPicName, SPR_CLIENT, texFlags );
	GC_HUD_CALL( "SPR_LoadExt done %s ok=%d", szPicName ? szPicName : "(null)", spr != NULL );

	if( spr == NULL )
		return 0;

	return (spr - clgame.sprites) + 1; // return index
}

/*
=========
pfnSPR_Load

function exported for support GoldSrc Monitor utility
=========
*/
HSPRITE EXPORT pfnSPR_Load( const char *szPicName );
HSPRITE EXPORT pfnSPR_Load( const char *szPicName )
{
	model_t *spr;

	GC_HUD_CALL( "SPR_Load begin %s", szPicName ? szPicName : "(null)" );
	spr = CL_LoadSpriteModel( szPicName, SPR_HUDSPRITE, 0 );
	GC_HUD_CALL( "SPR_Load done %s ok=%d", szPicName ? szPicName : "(null)", spr != NULL );

	if( spr == NULL )
		return 0;

	return (spr - clgame.sprites) + 1; // return index
}

/*
=============
CL_GetSpritePointer

=============
*/
static const model_t *CL_GetSpritePointer( HSPRITE hSprite )
{
	int index = hSprite - 1;

	if( index < 0 || index >= MAX_CLIENT_SPRITES )
		return NULL; // bad image

	model_t *mod = &clgame.sprites[index];

	if( mod->needload == NL_NEEDS_LOADED )
	{
		int type = FBitSet( mod->flags, MODEL_CLIENT ) ? SPR_HUDSPRITE : SPR_MAPSPRITE;

		if( CL_LoadHudSprite( mod->name, mod, type, mod->numtexinfo ))
			return mod;
	}

	if( mod->mempool )
	{
		mod->needload = NL_PRESENT;
		return mod;
	}

	return NULL;
}

/*
=========
pfnSPR_Frames

function exported for support GoldSrc Monitor utility
=========
*/
int EXPORT pfnSPR_Frames( HSPRITE hPic );
int EXPORT pfnSPR_Frames( HSPRITE hPic )
{
	int	numFrames = 0;

	R_GetSpriteParms( NULL, NULL, &numFrames, 0, CL_GetSpritePointer( hPic ));

	return numFrames;
}

/*
=========
pfnSPR_Height

=========
*/
static int GAME_EXPORT pfnSPR_Height( HSPRITE hPic, int frame )
{
	GC_HUD_CALL( "SPR_Height pic=%d frame=%d", hPic, frame );
	int	sprHeight = 0;

	R_GetSpriteParms( NULL, &sprHeight, NULL, frame, CL_GetSpritePointer( hPic ));

	return sprHeight;
}

/*
=========
pfnSPR_Width

=========
*/
static int GAME_EXPORT pfnSPR_Width( HSPRITE hPic, int frame )
{
	GC_HUD_CALL( "SPR_Width pic=%d frame=%d", hPic, frame );
	int	sprWidth = 0;

	R_GetSpriteParms( &sprWidth, NULL, NULL, frame, CL_GetSpritePointer( hPic ));

	return sprWidth;
}

/*
=========
pfnSPR_Set

=========
*/
static void GAME_EXPORT pfnSPR_Set( HSPRITE hPic, int r, int g, int b )
{
	GC_HUD_CALL( "SPR_Set pic=%d", hPic );
	const model_t *sprite = CL_GetSpritePointer( hPic );

	// a1ba: do not alter the state if invalid HSPRITE was passed
	if( !sprite )
		return;

	clgame.ds.pSprite = sprite;
	clgame.ds.spriteColor[0] = bound( 0, r, 255 );
	clgame.ds.spriteColor[1] = bound( 0, g, 255 );
	clgame.ds.spriteColor[2] = bound( 0, b, 255 );
	clgame.ds.spriteColor[3] = 255;
}

/*
=========
pfnSPR_Draw

=========
*/
static void GAME_EXPORT pfnSPR_Draw( int frame, int x, int y, const wrect_t *prc )
{
	GC_HUD_CALL( "SPR_Draw frame=%d x=%d y=%d", frame, x, y );
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAlpha );
	SPR_DrawGeneric( frame, x, y, -1, -1, prc );
}

/*
=========
pfnSPR_DrawHoles

=========
*/
static void GAME_EXPORT pfnSPR_DrawHoles( int frame, int x, int y, const wrect_t *prc )
{
	GC_HUD_CALL( "SPR_DrawHoles frame=%d x=%d y=%d", frame, x, y );
#if 1 // REFTODO
	ref.dllFuncs.GL_SetRenderMode( kRenderTransColor );
#else
	pglEnable( GL_ALPHA_TEST );
	pglBlendFunc( GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA );
	pglEnable( GL_BLEND );
#endif
	SPR_DrawGeneric( frame, x, y, -1, -1, prc );

#if 1
	ref.dllFuncs.GL_SetRenderMode( kRenderNormal );
#else
	pglDisable( GL_ALPHA_TEST );
	pglDisable( GL_BLEND );
#endif
}

/*
=========
pfnSPR_DrawAdditive

=========
*/
static void GAME_EXPORT pfnSPR_DrawAdditive( int frame, int x, int y, const wrect_t *prc )
{
	GC_HUD_CALL( "SPR_DrawAdditive frame=%d x=%d y=%d", frame, x, y );
#if 1 // REFTODO
	ref.dllFuncs.GL_SetRenderMode( kRenderTransAdd );
#else
	pglEnable( GL_BLEND );
	pglBlendFunc( GL_ONE, GL_ONE );
#endif

	SPR_DrawGeneric( frame, x, y, -1, -1, prc );

#if 1 // REFTODO
	ref.dllFuncs.GL_SetRenderMode( kRenderNormal );
#else
	pglDisable( GL_BLEND );
#endif
}

/*
=========
SPR_GetList

for parsing half-life scripts - hud.txt etc
=========
*/
static client_sprite_t *SPR_GetList( char *psz, int *piCount )
{
	GC_HUD_CALL( "SPR_GetList %s", psz ? psz : "(null)" );
	cached_spritelist_t	*pEntry = &clgame.sprlist[0];
	int		slot, index, numSprites = 0;
#if XASH_GAMECUBE
	int		gc_list_res = 640, gc_list_total = 0;
#endif
	byte *afile;
	char *pfile;
	string		token;

	if( piCount ) *piCount = 0;

	// see if already in list
	// NOTE: client.dll is cache hud.txt but reparse weapon lists again and again
	// obviously there a memory leak by-design. Cache the sprite lists to prevent it
	for( slot = 0; slot < MAX_CLIENT_SPRITES && pEntry->szListName[0]; slot++ )
	{
		pEntry = &clgame.sprlist[slot];

		if( !Q_stricmp( pEntry->szListName, psz ))
		{
			if( piCount ) *piCount = pEntry->count;
			return pEntry->pList;
		}
	}

	if( slot == MAX_CLIENT_SPRITES )
	{
		Con_Printf( S_ERROR "%s: overflow cache!\n", __func__ );
		return NULL;
	}

	if( !clgame.itemspath[0] )	// typically it's sprites\*.txt
		COM_ExtractFilePath( psz, clgame.itemspath );

#if XASH_GAMECUBE
	/* Read the list (hud.txt is 10 KiB) through the static HUD staging
	 * buffers, not the heap; NUL-terminated for the parser. */
	afile = CL_GCLoadHudTextFile( psz );
	if( !afile )
#endif
	afile = FS_LoadFile( psz, NULL, false );
	if( !afile ) return NULL;

	pfile = (char *)afile;
	pfile = COM_ParseFile( pfile, token, sizeof( token ));
	numSprites = Q_atoi( token );

	Q_strncpy( pEntry->szListName, psz, sizeof( pEntry->szListName ));

	// name, res, pic, x, y, w, h
	#if XASH_GAMECUBE
	/* Keep only the entries of the one resolution the client can pick here
	 * (GetSpriteRes: 640 on the 640x480 HUD screen, 320 below it). hud.txt
	 * alone has 257 entries for 320/640/1280/2560 (39 KiB); the 640 set is
	 * 62. The client filters by iRes itself, so the lists it sees are the
	 * same apart from the other resolutions. */
	gc_list_res = clgame.scrInfo.iWidth >= 640 ? 640 : 320;
	if( GC_HUD_LIST_FILTER )
	{
		char *scan = pfile;
		int n, kept = 0;

		for( n = 0; n < numSprites; n++ )
		{
			if(( scan = COM_ParseFile( scan, token, sizeof( token ))) == NULL )
				break;
			scan = COM_ParseFile( scan, token, sizeof( token ));
			if( Q_atoi( token ) == gc_list_res )
				kept++;
			for( int k = 0; k < 5; k++ )
				scan = COM_ParseFile( scan, token, sizeof( token ));
		}
		gc_list_total = numSprites;
		numSprites = kept;
	}
	Con_Reportf( "Xash3D GameCube: client sprite list alloc path=%s res=%d count=%d of %d bytes=%u\n",
		psz, gc_list_res, numSprites, gc_list_total, (unsigned)( sizeof( client_sprite_t ) * numSprites ));
	#endif
	#if XASH_GAMECUBE
	/*
	 * The retail client reparses weapon sprite lists throughout a map.  On
	 * GameCube those small, long-lived allocations fragment the client pool
	 * and eventually make a perfectly modest list fail even when the total
	 * free space is sufficient.  Reserve one contiguous cache at DLL load and
	 * carve lists from it instead.
	 */
	if( gc_sprite_list_pool && numSprites > 0 &&
		gc_sprite_list_pool_used + numSprites <= gc_sprite_list_pool_capacity )
	{
		pEntry->pList = &gc_sprite_list_pool[gc_sprite_list_pool_used];
		gc_sprite_list_pool_used += numSprites;
		memset( pEntry->pList, 0, sizeof( client_sprite_t ) * numSprites );
		Con_Reportf( "Xash3D GameCube: client sprite list pool offset=%d\n",
			gc_sprite_list_pool_used - numSprites );
	}
	else
	#endif
		pEntry->pList = Mem_Calloc( cls.mempool, sizeof( client_sprite_t ) * numSprites );

	for( index = 0; index < numSprites; index++ )
	{
		if(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) == NULL )
			break;

		Q_strncpy( pEntry->pList[index].szName, token, sizeof( pEntry->pList[0].szName ));

		// read resolution
		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		pEntry->pList[index].iRes = Q_atoi( token );
#if XASH_GAMECUBE
		if( GC_HUD_LIST_FILTER && pEntry->pList[index].iRes != gc_list_res )
		{
			/* another resolution: skip its sprite name and rectangle */
			for( int k = 0; k < 5; k++ )
				pfile = COM_ParseFile( pfile, token, sizeof( token ));
			if( --gc_list_total < 0 )
				break;
			index--;
			continue;
		}
		if( GC_HUD_LIST_FILTER )
			gc_list_total--;
#endif

		// read spritename
		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		Q_strncpy( pEntry->pList[index].szSprite, token, sizeof( pEntry->pList[0].szSprite ));

		// parse rectangle
		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		pEntry->pList[index].rc.left = Q_atoi( token );

		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		pEntry->pList[index].rc.top = Q_atoi( token );

		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		pEntry->pList[index].rc.right = pEntry->pList[index].rc.left + Q_atoi( token );

		pfile = COM_ParseFile( pfile, token, sizeof( token ));
		pEntry->pList[index].rc.bottom = pEntry->pList[index].rc.top + Q_atoi( token );

		pEntry->count++;
	}

	if( index < numSprites )
		Con_DPrintf( S_WARN "unexpected end of %s (%i should be %i)\n", psz, numSprites, index );
	if( piCount ) *piCount = pEntry->count;
#if XASH_GAMECUBE
	if( afile == gc_hud_spr_bss || Image_GCIsMdlDecode( afile ))
		CL_GCReleaseHudSpriteBss( afile );
	else
#endif
	Mem_Free( afile );

	return pEntry->pList;
}

/*
=============
CL_FillRGBA

=============
*/
static void GAME_EXPORT CL_FillRGBA( int x, int y, int w, int h, int r, int g, int b, int a )
{
	GC_HUD_CALL( "FillRGBA x=%d y=%d w=%d h=%d", x, y, w, h );
	float x_ = x, y_ = y, w_ = w, h_ = h;

	r = bound( 0, r, 255 );
	g = bound( 0, g, 255 );
	b = bound( 0, b, 255 );
	a = bound( 0, a, 255 );

	SPR_AdjustSize( &x_, &y_, &w_, &h_ );

	ref.dllFuncs.FillRGBA( kRenderTransAdd, x_, y_, w_, h_, r, g, b, a );
}

/*
=============
pfnGetScreenInfo

get actual screen info
=============
*/
int GAME_EXPORT CL_GetScreenInfo( SCREENINFO *pscrinfo )
{
	GC_HUD_CALL( "GetScreenInfo" );
	qboolean apply_scale_factor = false; // we don't want floating point inaccuracies
	float scale_factor = hud_scale.value;

	if( FBitSet( hud_fontscale.flags, FCVAR_CHANGED ))
	{
		CL_FreeFont( &cls.creditsFont );
		SCR_LoadCreditsFont();

		ClearBits( hud_fontscale.flags, FCVAR_CHANGED );
	}

	// setup screen info
	clgame.scrInfo.iSize = sizeof( clgame.scrInfo );
	clgame.scrInfo.iFlags = SCRINFO_SCREENFLASH;

	if( hud_scale.value >= 320.0f && hud_scale.value >= hud_scale_minimal_width.value )
	{
		scale_factor = refState.width / hud_scale.value;
		apply_scale_factor = scale_factor > 1.0f;
	}
	else if( scale_factor && scale_factor != 1.0f )
	{
		float scaled_width = (float)refState.width / scale_factor;
		if( scaled_width >= hud_scale_minimal_width.value )
			apply_scale_factor = true;
	}

#if XASH_GAMECUBE && !( defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK )
	/* Half-Life (Day of Defeat keeps its own HUD layout).
	 * The soft framebuffer is 320x240 (tip-safe), but the HUD is drawn by
	 * Flipper straight into the 640x480 EFB (R_GXDrawStretchPic maps the
	 * 320x240 logical surface onto the whole EFB). Give the client the
	 * retail 640x480 screen: it picks the 640 sheets of hud.txt and lays
	 * them out as retail does, and SPR_AdjustSize halves every rectangle in
	 * floats, so each 640 texel lands on one EFB pixel. */
	if( !apply_scale_factor && refState.width > 0 && refState.width <= 320
		&& refState.height > 0 && refState.height <= 240 )
	{
		clgame.scrInfo.iWidth = refState.width * 2;
		clgame.scrInfo.iHeight = refState.height * 2;
		ClearBits( clgame.scrInfo.iFlags, SCRINFO_STRETCHED );
	}
	else
#endif
	if( apply_scale_factor )
	{
		clgame.scrInfo.iWidth = (float)refState.width / scale_factor;
		clgame.scrInfo.iHeight = (float)refState.height / scale_factor;
		SetBits( clgame.scrInfo.iFlags, SCRINFO_STRETCHED );
	}
	else
	{
		clgame.scrInfo.iWidth = refState.width;
		clgame.scrInfo.iHeight = refState.height;
		ClearBits( clgame.scrInfo.iFlags, SCRINFO_STRETCHED );
	}

	if( !pscrinfo ) return 0;

	if( pscrinfo->iSize != clgame.scrInfo.iSize )
		clgame.scrInfo.iSize = pscrinfo->iSize;

	// copy screeninfo out
	memcpy( pscrinfo, &clgame.scrInfo, clgame.scrInfo.iSize );

	return 1;
}

/*
=============
pfnSetCrosshair

setup crosshair
=============
*/
static void GAME_EXPORT pfnSetCrosshair( HSPRITE hspr, wrect_t rc, int r, int g, int b )
{

	clgame.ds.rgbaCrosshair[0] = (byte)r;
	clgame.ds.rgbaCrosshair[1] = (byte)g;
	clgame.ds.rgbaCrosshair[2] = (byte)b;
	clgame.ds.rgbaCrosshair[3] = (byte)0xFF;
	clgame.ds.pCrosshair = CL_GetSpritePointer( hspr );
	clgame.ds.rcCrosshair = rc;
}


/*
=============
pfnCvar_RegisterVariable

=============
*/
static cvar_t *GAME_EXPORT pfnCvar_RegisterClientVariable( const char *szName, const char *szValue, int flags )
{
	// a1ba: try to mitigate outdated client.dll vulnerabilities
	if( !Q_stricmp( szName, "motdfile" )
		|| !Q_stricmp( szName, "sensitivity" ))
		flags |= FCVAR_PRIVILEGED;

	return (cvar_t *)Cvar_Get( szName, szValue, flags|FCVAR_CLIENTDLL, Cvar_BuildAutoDescription( szName, flags|FCVAR_CLIENTDLL ));
}

static int GAME_EXPORT Cmd_AddClientCommand( const char *cmd_name, xcommand_t function )
{
	int flags = CMD_CLIENTDLL;

	// a1ba: try to mitigate outdated client.dll vulnerabilities
	if( !Q_stricmp( cmd_name, "motd_write" ))
		flags |= CMD_PRIVILEGED;

	return Cmd_AddCommandEx( cmd_name, function, "client command", flags, __func__ );
}

/*
=============
pfnHookUserMsg

=============
*/
static int GAME_EXPORT pfnHookUserMsg( const char *pszName, pfnUserMsgHook pfn )
{
	int	i;

	// ignore blank names or invalid callbacks
	if( !pszName || !*pszName || !pfn )
		return 0;

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: HookUserMsg begin name=%s\n", pszName );
#endif

	for( i = 0; i < MAX_USER_MESSAGES && clgame.msg[i].name[0]; i++ )
	{
		// see if already hooked
		if( !Q_stricmp( clgame.msg[i].name, pszName ))
		{
#if XASH_GAMECUBE
			Con_Reportf( "Xash3D GameCube: HookUserMsg existing name=%s slot=%d\n", pszName, i );
#endif
			return 1;
		}
	}

	if( i == MAX_USER_MESSAGES )
	{
		Host_Error( "%s: MAX_USER_MESSAGES hit!\n", __func__ );
		return 0;
	}

	// hook new message
	Q_strncpy( clgame.msg[i].name, pszName, sizeof( clgame.msg[i].name ));
	clgame.msg[i].func = pfn;

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: HookUserMsg ready name=%s slot=%d\n", pszName, i );
#endif

	return 1;
}

/*
=============
pfnServerCmd

=============
*/
static int GAME_EXPORT pfnServerCmd( const char *szCmdString )
{
	if( COM_StringEmptyOrNULL( szCmdString ))
		return 0;

	// just like the client typed "cmd xxxxx" at the console
	MSG_BeginClientCmd( &cls.netchan.message, clc_stringcmd );
	MSG_WriteString( &cls.netchan.message, szCmdString );

	return 1;
}

/*
=============
pfnClientCmd

=============
*/
static int GAME_EXPORT pfnClientCmd( const char *szCmdString )
{
	if( COM_StringEmptyOrNULL( szCmdString ))
		return 0;

	if( cls.initialized )
	{
		Cbuf_AddText( szCmdString );
		Cbuf_AddText( "\n" );
	}
	else
	{
		// will exec later
		Q_strncat( host.deferred_cmd, szCmdString, sizeof( host.deferred_cmd ));
		Q_strncat( host.deferred_cmd, "\n", sizeof( host.deferred_cmd ));
	}

	return 1;
}

/*
=============
pfnFilteredClientCmd
=============
*/
static int GAME_EXPORT pfnFilteredClientCmd( const char *szCmdString )
{
	if( COM_StringEmptyOrNULL( szCmdString ))
		return 0;

	// a1ba:
	// there should be stufftext validator, that checks
	// hardcoded commands and disallows them before passing to
	// filtered buffer, returning 0
	// I've replaced it by hooking potentially exploitable
	// commands and variables(motd_write, motdfile, etc) in client interfaces

	Cbuf_AddFilteredText( szCmdString );
	Cbuf_AddFilteredText( "\n" );

	return 1;
}

/*
=============
pfnGetPlayerInfo

=============
*/
static void GAME_EXPORT pfnGetPlayerInfo( int ent_num, hud_player_info_t *pinfo )
{
	ent_num -= 1; // player list if offset by 1 from ents

	if( ent_num >= cl.maxclients || ent_num < 0 || !cl.players[ent_num].name[0] )
	{
		pinfo->name = NULL;
		pinfo->thisplayer = false;
		return;
	}

	player_info_t *player = &cl.players[ent_num];
	pinfo->thisplayer = ( ent_num == cl.playernum ) ? true : false;
	pinfo->name = player->name;
	pinfo->model = player->model;
	pinfo->spectator = player->spectator;
	pinfo->ping = player->ping;
	pinfo->packetloss = player->packet_loss;
	pinfo->topcolor = player->topcolor;
	pinfo->bottomcolor = player->bottomcolor;
}

/*
=============
pfnPlaySoundByName

=============
*/
static void GAME_EXPORT pfnPlaySoundByName( const char *szSound, float volume )
{
	int hSound = S_RegisterSound( szSound );
	S_StartSound( NULL, cl.viewentity, CHAN_ITEM, hSound, volume, ATTN_NORM, PITCH_NORM, SND_STOP_LOOPING );
}

/*
=============
pfnPlaySoundByIndex

=============
*/
static void GAME_EXPORT pfnPlaySoundByIndex( int iSound, float volume )
{
	// make sure what we in-bounds
	iSound = bound( 0, iSound, MAX_SOUNDS );
	int hSound = cl.sound_index[iSound];
	if( !hSound ) return;

	S_StartSound( NULL, cl.viewentity, CHAN_ITEM, hSound, volume, ATTN_NORM, PITCH_NORM, SND_STOP_LOOPING );
}

/*
=============
pfnTextMessageGet

returns specified message from titles.txt
=============
*/
client_textmessage_t *CL_TextMessageGet( const char *pName )
{
	GC_HUD_CALL( "TextMessageGet %s", pName ? pName : "(null)" );
	int	i;

	// first check internal messages
	if( Q_strlen( pName ) == sizeof( TEXT_MSGNAME ) // including the digit
		&& !Q_strncmp( pName, TEXT_MSGNAME, sizeof( TEXT_MSGNAME ) - 1 ))
	{
		i = pName[sizeof( TEXT_MSGNAME ) - 1] - '0';

		if( i >= 0 && i < MAX_TEXTCHANNELS )
			return cl_textmessage + i;
	}

	// find desired message
	for( i = 0; i < clgame.numTitles; i++ )
	{
		if( !Q_stricmp( pName, clgame.titles[i].pName ))
			return clgame.titles + i;
	}
	return NULL; // found nothing
}

/*
=============
pfnDrawCharacter

returns drawed chachter width (in real screen pixels)
=============
*/
static int GAME_EXPORT pfnDrawCharacter( int x, int y, int number, int r, int g, int b )
{
	GC_HUD_CALL( "DrawCharacter x=%d y=%d ch=%d", x, y, number );
	rgba_t color = { r, g, b, 255 };
	int flags = FONT_DRAW_HUD;

	if( hud_utf8.value )
		flags |= FONT_DRAW_UTF8;

	return CL_DrawCharacter( x, y, number, color, &cls.creditsFont, flags );
}

/*
=============
pfnDrawConsoleString

drawing string like a console string
=============
*/
int GAME_EXPORT pfnDrawConsoleString( int x, int y, char *string )
{
	GC_HUD_CALL( "DrawConsoleString x=%d y=%d", x, y );
#if XASH_GAMECUBE
	cl_font_t *font = CL_GetConsoleDrawFont();
#else
	cl_font_t *font = Con_GetFont( con_fontsize.value );
#endif
	rgba_t color;
	Vector4Copy( clgame.ds.textColor, color );
	Vector4Set( clgame.ds.textColor, 255, 255, 255, 255 );

	return x + CL_DrawString( x, y, string, color, font, FONT_DRAW_UTF8 | FONT_DRAW_HUD );
}

/*
=============
pfnDrawSetTextColor

set color for anything
=============
*/
void GAME_EXPORT pfnDrawSetTextColor( float r, float g, float b )
{
	// bound color and convert to byte
	clgame.ds.textColor[0] = (byte)bound( 0, r * 255, 255 );
	clgame.ds.textColor[1] = (byte)bound( 0, g * 255, 255 );
	clgame.ds.textColor[2] = (byte)bound( 0, b * 255, 255 );
	clgame.ds.textColor[3] = (byte)0xFF;
}

/*
=============
pfnDrawConsoleStringLen

compute string length in screen pixels
=============
*/
void GAME_EXPORT pfnDrawConsoleStringLen( const char *pText, int *length, int *height )
{
	GC_HUD_CALL( "DrawConsoleStringLen" );
#if XASH_GAMECUBE
	cl_font_t *font = CL_GetConsoleDrawFont();
#else
	cl_font_t *font = Con_GetFont( con_fontsize.value );
#endif

	if( height ) *height = font->charHeight;
	CL_DrawStringLen( font, pText, length, NULL, FONT_DRAW_UTF8 | FONT_DRAW_HUD );
}

/*
=============
pfnConsolePrint

prints directly into console (can skip notify)
=============
*/
static void GAME_EXPORT pfnConsolePrint( const char *string )
{
	if( COM_StringEmptyOrNULL( string ))
		return;

	// WON GoldSrc behavior
	if( string[0] != 1 )
		Con_Printf( "%s", string );
	else
		Con_NPrintf( 0, "%s", string + 1 );
}

/*
=============
pfnCenterPrint

holds and fade message at center of screen
like trigger_multiple message in q1
=============
*/
static void GAME_EXPORT pfnCenterPrint( const char *string )
{
	CL_CenterPrint( string, 0.25f );
}

/*
=========
GetWindowCenterX

=========
*/
static int GAME_EXPORT pfnGetWindowCenterX( void )
{
	int x = 0;

#if XASH_WIN32
	if( m_ignore.value )
	{
		POINT pos;
		GetCursorPos( &pos );
		return pos.x;
	}
#endif

#if XASH_SDL >= 2
	SDL_GetWindowPosition( host.hWnd, &x, NULL );
#endif

	return host.window_center_x + x;
}

/*
=========
GetWindowCenterY

=========
*/
static int GAME_EXPORT pfnGetWindowCenterY( void )
{
	int y = 0;

#if XASH_WIN32
	if( m_ignore.value )
	{
		POINT pos;
		GetCursorPos( &pos );
		return pos.y;
	}
#endif

#if XASH_SDL >= 2
	SDL_GetWindowPosition( host.hWnd, NULL, &y );
#endif

	return host.window_center_y + y;
}

/*
=============
pfnGetViewAngles

return interpolated angles from previous frame
=============
*/
static void GAME_EXPORT pfnGetViewAngles( float *angles )
{
	if( angles ) VectorCopy( cl.viewangles, angles );
}

/*
=============
pfnSetViewAngles

return interpolated angles from previous frame
=============
*/
static void GAME_EXPORT pfnSetViewAngles( float *angles )
{
	if( angles ) VectorCopy( angles, cl.viewangles );
}

/*
=============
pfnPhysInfo_ValueForKey

=============
*/
static const char* GAME_EXPORT pfnPhysInfo_ValueForKey( const char *key )
{
	return Info_ValueForKey( cls.physinfo, key );
}

/*
=============
pfnServerInfo_ValueForKey

=============
*/
static const char* GAME_EXPORT pfnServerInfo_ValueForKey( const char *key )
{
	return Info_ValueForKey( cl.serverinfo, key );
}

/*
=============
pfnGetClientMaxspeed

value that come from server
=============
*/
static float GAME_EXPORT pfnGetClientMaxspeed( void )
{
	return cl.local.maxspeed;
}

/*
=============
pfnIsNoClipping

=============
*/
static int GAME_EXPORT pfnIsNoClipping( void )
{
	return ( cl.frames[cl.parsecountmod].playerstate[cl.playernum].movetype == MOVETYPE_NOCLIP );
}

/*
=============
pfnGetViewModel

=============
*/
static cl_entity_t *GAME_EXPORT CL_GetViewModel( void )
{
	return &clgame.viewent;
}

/*
=============
pfnGetClientTime

=============
*/
static float GAME_EXPORT pfnGetClientTime( void )
{
	GC_HUD_CALL( "GetClientTime" );
	return cl.time;
}

/*
=============
pfnCalcShake

=============
*/
static void GAME_EXPORT pfnCalcShake( void )
{
	screen_shake_t *const shake = &clgame.shake;

	if( cl.time > shake->time || shake->amplitude <= 0 || shake->frequency <= 0 || shake->duration <= 0 )
	{
		// reset shake
		if( shake->time != 0 )
		{
			shake->time = 0;
			shake->applied_angle = 0;
			VectorClear( shake->applied_offset );
			Mobile_StopVibration();
		}

		return;
	}

	float frametime = cl_clientframetime();

	if( cl.time > shake->next_shake )
	{
		// get next shake time based on frequency over duration
		shake->next_shake = (float)cl.time + shake->frequency / shake->duration;

		// randomize each shake
		for( int i = 0; i < 3; i++ )
			shake->offset[i] = COM_RandomFloat( -shake->amplitude, shake->amplitude );
		shake->angle = COM_RandomFloat( -shake->amplitude * 0.25f, shake->amplitude * 0.25f );
	}

	// get initial fraction and frequency values over the duration
	float fraction = ((float)cl.time - shake->time ) / shake->duration;
	float freq = fraction != 0.0f ? ( shake->frequency / fraction ) * shake->frequency : 0.0f;

	// keep motors running slightly past the frame so they stop by themselves if the shake is never updated again
	Mobile_ShakeVibrate( shake->amplitude * fraction * fraction, shake->frequency, 100.0f );

	// quickly approach zero but apply time over sine wave
	fraction *= fraction * sin( cl.time * freq );

	// apply shake offset
	for( int i = 0; i < 3; i++ )
		shake->applied_offset[i] = shake->offset[i] * fraction;

	// apply roll angle
	shake->applied_angle = shake->angle * fraction;

	// decrease amplitude, but slower on longer shakes or higher frequency
	shake->amplitude -= shake->amplitude * ( frametime / ( shake->frequency * shake->duration ));
}

/*
=============
pfnApplyShake

=============
*/
static void GAME_EXPORT pfnApplyShake( float *origin, float *angles, float factor )
{
	if( origin )
		VectorMA( origin, factor, clgame.shake.applied_offset, origin );

	if( angles )
		angles[ROLL] += clgame.shake.applied_angle * factor;
}

/*
=============
pfnIsSpectateOnly

=============
*/
static int GAME_EXPORT pfnIsSpectateOnly( void )
{
	return (cls.spectator != 0);
}

/*
=============
pfnPointContents

=============
*/
int GAME_EXPORT PM_CL_PointContents( const float *p, int *truecontents )
{
	return PM_PointContentsPmove( clgame.pmove, p, truecontents );
}

pmtrace_t *PM_CL_TraceLine( float *start, float *end, int flags, int usehull, int ignore_pe )
{
	return PM_TraceLine( clgame.pmove, start, end, flags, usehull, ignore_pe );
}

static void GAME_EXPORT pfnPlaySoundByNameAtLocation( char *szSound, float volume, float *origin )
{
	int hSound = S_RegisterSound( szSound );
	S_StartSound( origin, cl.viewentity, CHAN_AUTO, hSound, volume, ATTN_NORM, PITCH_NORM, 0 );
}

/*
=============
pfnPrecacheEvent

=============
*/
static word GAME_EXPORT pfnPrecacheEvent( int type, const char* psz )
{
	return CL_EventIndex( psz );
}

/*
=============
pfnHookEvent

=============
*/
static void GAME_EXPORT pfnHookEvent( const char *filename, pfnEventHook pfn )
{
	char		name[64];
	cl_user_event_t	*ev;
	int		i;

	// ignore blank names
	if( !filename || !*filename )
		return;

	Q_strncpy( name, filename, sizeof( name ));
	COM_FixSlashes( name );

	// find an empty slot
	for( i = 0; i < MAX_EVENTS; i++ )
	{
		ev = clgame.events[i];
		if( !ev ) break;

		if( !Q_stricmp( name, ev->name ) && ev->func != NULL )
		{
			Con_Reportf( S_WARN "%s: %s already hooked!\n", __func__, name );
			return;
		}
	}

	CL_RegisterEvent( i, name, pfn );
}

/*
=============
pfnKillEvent

=============
*/
static void GAME_EXPORT pfnKillEvents( int entnum, const char *eventname )
{
	word eventIndex = CL_EventIndex( eventname );

	if( eventIndex >= MAX_EVENTS )
		return;

	if( entnum < 0 || entnum >= clgame.maxEntities )
		return;

	event_state_t *es = &cl.events;

	// find all events with specified index and kill it
	for( int i = 0; i < MAX_EVENT_QUEUE; i++ )
	{
		event_info_t *ei = &es->ei[i];

		if( ei->index == eventIndex && ei->entity_index == entnum )
		{
			CL_ResetEvent( ei );
			break;
		}
	}
}

/*
=============
pfnPlaySound

=============
*/
static void GAME_EXPORT pfnPlaySound( int ent, float *org, int chan, const char *samp, float vol, float attn, int flags, int pitch )
{
	S_StartSound( org, ent, chan, S_RegisterSound( samp ), vol, attn, pitch, flags );
}

/*
=============
CL_FindModelIndex

=============
*/
static int GAME_EXPORT CL_FindModelIndex( const char *m )
{
	char filepath[MAX_QPATH];

	if( COM_StringEmptyOrNULL( m ))
		return 0;

	Q_strncpy( filepath, m, sizeof( filepath ));
	COM_FixSlashes( filepath );

	for( int i = 0; i < cl.nummodels; i++ )
	{
		if( !cl.models[i+1] )
			continue;

		if( !Q_stricmp( cl.models[i+1]->name, filepath ))
			return i+1;
	}

	return 0;
}

/*
=============
pfnIsLocal

=============
*/
static int GAME_EXPORT pfnIsLocal( int playernum )
{
	if( playernum == cl.playernum )
		return true;
	return false;
}

/*
=============
pfnLocalPlayerDucking

=============
*/
static int GAME_EXPORT pfnLocalPlayerDucking( void )
{
	return (cl.local.usehull == 1) ? true : false;
}

/*
=============
pfnLocalPlayerViewheight

=============
*/
static void GAME_EXPORT pfnLocalPlayerViewheight( float *view_ofs )
{
	if( view_ofs ) VectorCopy( cl.viewheight, view_ofs );
}

/*
=============
pfnLocalPlayerBounds

=============
*/
static void GAME_EXPORT pfnLocalPlayerBounds( int hull, float *mins, float *maxs )
{
	if( hull >= 0 && hull < 4 )
	{
		if( mins ) VectorCopy( host.player_mins[hull], mins );
		if( maxs ) VectorCopy( host.player_maxs[hull], maxs );
	}
}

/*
=============
pfnIndexFromTrace

=============
*/
static int GAME_EXPORT pfnIndexFromTrace( struct pmtrace_s *pTrace )
{
	// Velaron: pTrace->ent < clgame.pmove->numphysent breaks compatibility with mods that call the function after CL_PopPMStates
	if( pTrace->ent >= 0 && pTrace->ent < ARRAYSIZE( clgame.pmove->physents ))
	{
		// return cl.entities number
		return clgame.pmove->physents[pTrace->ent].info;
	}

	return -1;
}

/*
=============
pfnGetPhysent

=============
*/
physent_t *pfnGetPhysent( int idx )
{
	if( idx >= 0 && idx < clgame.pmove->numphysent )
	{
		// return physent
		return &clgame.pmove->physents[idx];
	}
	return NULL;
}

/*
=============
pfnGetVisent

=============
*/
static physent_t *pfnGetVisent( int idx )
{
	if( idx >= 0 && idx < clgame.pmove->numvisent )
	{
		// return physent
		return &clgame.pmove->visents[idx];
	}
	return NULL;
}

static int GAME_EXPORT CL_TestLine( const vec3_t start, const vec3_t end, int flags )
{
	return PM_TestLineExt( clgame.pmove, clgame.pmove->physents, clgame.pmove->numphysent, start, end, flags );
}

/*
=============
CL_PushTraceBounds

=============
*/
static void GAME_EXPORT CL_PushTraceBounds( int hullnum, const float *mins, const float *maxs )
{
	if( !host.trace_bounds_pushed )
	{
		memcpy( host.player_mins_backup, host.player_mins, sizeof( host.player_mins_backup ));
		memcpy( host.player_maxs_backup, host.player_maxs, sizeof( host.player_maxs_backup ));

		host.trace_bounds_pushed = true;
	}

	hullnum = bound( 0, hullnum, 3 );
	VectorCopy( mins, host.player_mins[hullnum] );
	VectorCopy( maxs, host.player_maxs[hullnum] );
}

/*
=============
CL_PopTraceBounds

=============
*/
static void GAME_EXPORT CL_PopTraceBounds( void )
{
	if( !host.trace_bounds_pushed )
	{
		Con_Reportf( S_ERROR "%s called without push!\n", __func__ );
		return;
	}

	host.trace_bounds_pushed = false;
	memcpy( host.player_mins, host.player_mins_backup, sizeof( host.player_mins ));
	memcpy( host.player_maxs, host.player_maxs_backup, sizeof( host.player_maxs ));
}

/*
=============
pfnSetTraceHull

=============
*/
static void GAME_EXPORT CL_SetTraceHull( int hull )
{
	clgame.pmove->usehull = bound( 0, hull, 3 );
}

/*
=============
pfnPlayerTrace

=============
*/
static void GAME_EXPORT CL_PlayerTrace( float *start, float *end, int traceFlags, int ignore_pe, pmtrace_t *tr )
{
	if( !tr ) return;
	*tr = PM_PlayerTraceExt( clgame.pmove, start, end, traceFlags, clgame.pmove->numphysent, clgame.pmove->physents, ignore_pe, NULL );
}

/*
=============
pfnPlayerTraceExt

=============
*/
static void GAME_EXPORT CL_PlayerTraceExt( float *start, float *end, int traceFlags, int (*pfnIgnore)( physent_t *pe ), pmtrace_t *tr )
{
	if( !tr ) return;
	*tr = PM_PlayerTraceExt( clgame.pmove, start, end, traceFlags, clgame.pmove->numphysent, clgame.pmove->physents, -1, pfnIgnore );
}

/*
=============
CL_TraceTexture

=============
*/
const char * GAME_EXPORT PM_CL_TraceTexture( int ground, float *vstart, float *vend )
{
	return PM_TraceTexture( clgame.pmove, ground, vstart, vend );
}

/*
=============
pfnTraceSurface

=============
*/
struct msurface_s *pfnTraceSurface( int ground, float *vstart, float *vend )
{
	return PM_TraceSurfacePmove( clgame.pmove, ground, vstart, vend );
}

/*
=============
pfnGetMovevars

=============
*/
static movevars_t *pfnGetMoveVars( void )
{
	return &clgame.movevars;
}

/*
=============
pfnStopAllSounds

=============
*/
static void GAME_EXPORT pfnStopAllSounds( int ent, int entchannel )
{
	S_StopSound( ent, entchannel, NULL );
}

/*
=============
CL_LoadModel

=============
*/
model_t *CL_LoadModel( const char *modelname, int *index )
{
	int	i;

	if( index ) *index = -1;

	if(( i = CL_FindModelIndex( modelname )) == 0 )
		return NULL;

	if( index ) *index = i;

	return CL_ModelHandle( i );
}

static int GAME_EXPORT CL_AddEntity( int entityType, cl_entity_t *pEnt )
{
	if( !pEnt ) return false;

	// clear effects for all temp entities
	if( !pEnt->index ) pEnt->curstate.effects = 0;

	// let the render reject entity without model
	return CL_AddVisibleEntity( pEnt, entityType );
}

/*
=============
pfnGetGameDirectory

=============
*/
static const char *pfnGetGameDirectory( void )
{
	static char	szGetGameDir[MAX_SYSPATH];

	Q_strncpy( szGetGameDir, GI->gamefolder, sizeof( szGetGameDir ));
	return szGetGameDir;
}

/*
=============
pfnGetLevelName

=============
*/
static const char *pfnGetLevelName( void )
{
	GC_HUD_CALL( "GetLevelName" );
	static char	mapname[64];

	// a1ba: don't return maps/.bsp if no map is loaded yet
	// in GoldSrc this is handled by cl.levelname field but we don't have it
	// so emulate this behavior here
	if( cls.state >= ca_connected && !COM_StringEmpty( clgame.mapname ))
		Q_snprintf( mapname, sizeof( mapname ), "maps/%s.bsp", clgame.mapname );
	else mapname[0] = '\0'; // not in game

	return mapname;
}

/*
=============
pfnGetScreenFade

=============
*/
static void GAME_EXPORT pfnGetScreenFade( struct screenfade_s *fade )
{
	GC_HUD_CALL( "GetScreenFade" );
	if( fade ) *fade = clgame.fade;
}

/*
=============
pfnSetScreenFade

=============
*/
static void GAME_EXPORT pfnSetScreenFade( struct screenfade_s *fade )
{
	if( fade ) clgame.fade = *fade;
}

/*
=============
pfnLoadMapSprite

=============
*/
static model_t *pfnLoadMapSprite( const char *filename )
{
	model_t *mod = Mod_FindName( filename, false );

	if( CL_LoadHudSprite( filename, mod, SPR_MAPSPRITE, 0 ))
		return mod;

	return NULL;
}

/*
=============
COM_AddAppDirectoryToSearchPath

=============
*/
static void GAME_EXPORT COM_AddAppDirectoryToSearchPath( const char *pszBaseDir, const char *appName )
{
	FS_AddGameHierarchy( pszBaseDir, FS_NOWRITE_PATH );
}


/*
===========
COM_ExpandFilename

Finds the file in the search path, copies over the name with the full path name.
This doesn't search in the pak file.
===========
*/
static int GAME_EXPORT COM_ExpandFilename( const char *fileName, char *nameOutBuffer, int nameOutBufferSize )
{
	char		result[MAX_SYSPATH];

	if( COM_StringEmptyOrNULL( fileName ) || !nameOutBuffer || nameOutBufferSize <= 0 )
		return 0;

	// filename examples:
	// media\sierra.avi - D:\Xash3D\valve\media\sierra.avi
	// models\barney.mdl - D:\Xash3D\bshift\models\barney.mdl
	if( g_fsapi.GetFullDiskPath( result, sizeof( result ), fileName, false ))
	{
		// check for enough room
		if( Q_strlen( result ) > nameOutBufferSize )
			return 0;

		Q_strncpy( nameOutBuffer, result, nameOutBufferSize );
		return 1;
	}
	return 0;
}

/*
=============
PlayerInfo_ValueForKey

=============
*/
static const char *PlayerInfo_ValueForKey( int playerNum, const char *key )
{
	// find the player
	if(( playerNum > cl.maxclients ) || ( playerNum < 1 ))
		return NULL;

	if( !cl.players[playerNum-1].name[0] )
		return NULL;

	return Info_ValueForKey( cl.players[playerNum-1].userinfo, key );
}

/*
=============
PlayerInfo_SetValueForKey

=============
*/
static void GAME_EXPORT PlayerInfo_SetValueForKey( const char *key, const char *value )
{
	if( !Q_strcmp( Info_ValueForKey( cls.userinfo, key ), value ))
		return; // no changes ?

	convar_t *var = Cvar_FindVar( key );

	if( var && FBitSet( var->flags, FCVAR_USERINFO ))
	{
		Cvar_DirectSet( var, value );
	}
	else if( Info_SetValueForStarKey( cls.userinfo, key, value, sizeof( cls.userinfo )))
	{
		// time to update server copy of userinfo
		CL_UpdateInfo( key, value );
	}
}

/*
=============
pfnGetPlayerUniqueID

=============
*/
static qboolean GAME_EXPORT pfnGetPlayerUniqueID( int iPlayer, char playerID[16] )
{
	if( iPlayer < 1 || iPlayer > cl.maxclients )
		return false;

	// make sure there is a player here..
	if( !cl.players[iPlayer-1].userinfo[0] || !cl.players[iPlayer-1].name[0] )
		return false;

	memcpy( playerID, cl.players[iPlayer-1].hashedcdkey, 16 );
	return true;
}

/*
=============
pfnGetTrackerIDForPlayer

obsolete, unused
=============
*/
static int GAME_EXPORT pfnGetTrackerIDForPlayer( int playerSlot )
{
	return 0;
}

/*
=============
pfnGetPlayerForTrackerID

obsolete, unused
=============
*/
static int GAME_EXPORT pfnGetPlayerForTrackerID( int trackerID )
{
	return 0;
}

/*
=============
pfnServerCmdUnreliable

=============
*/
static int GAME_EXPORT pfnServerCmdUnreliable( char *szCmdString )
{
	if( COM_StringEmptyOrNULL( szCmdString ))
		return 0;

	MSG_BeginClientCmd( &cls.datagram, clc_stringcmd );
	MSG_WriteString( &cls.datagram, szCmdString );

	return 1;
}

/*
=============
pfnGetMousePos

=============
*/
static void GAME_EXPORT pfnGetMousePos( struct tagPOINT *ppt )
{
	if( !ppt )
		return;

	int x, y;
	Platform_GetMousePos( &x, &y );

	ppt->x = x;
	ppt->y = y;
}

/*
=============
pfnSetMouseEnable

legacy of dinput code
=============
*/
static void GAME_EXPORT pfnSetMouseEnable( qboolean fEnable )
{
}


/*
=============
pfnGetServerTime

=============
*/
static float GAME_EXPORT pfnGetClientOldTime( void )
{
	return cl.oldtime;
}

/*
=============
pfnGetGravity

=============
*/
static float GAME_EXPORT pfnGetGravity( void )
{
	return clgame.movevars.gravity;
}

/*
=============
pfnEnableTexSort

TODO: implement
=============
*/
static void GAME_EXPORT pfnEnableTexSort( int enable )
{
}

/*
=============
pfnSetLightmapColor

TODO: implement
=============
*/
static void GAME_EXPORT pfnSetLightmapColor( float red, float green, float blue )
{
}

/*
=============
pfnSetLightmapScale

TODO: implement
=============
*/
static void GAME_EXPORT pfnSetLightmapScale( float scale )
{
}

/*
=============
pfnSPR_DrawGeneric

=============
*/
static void GAME_EXPORT pfnSPR_DrawGeneric( int frame, int x, int y, const wrect_t *prc, int blendsrc, int blenddst, int width, int height )
{
	GC_HUD_CALL( "SPR_DrawGeneric frame=%d x=%d y=%d", frame, x, y );
#if 0 // REFTODO:
	pglEnable( GL_BLEND );
	pglBlendFunc( blendsrc, blenddst ); // g-cont. are params is valid?
#endif
#if XASH_GAMECUBE
	/* The DoD retail HUD draws its 640-res art at real size on the 320x240
	 * HUD space through this call: masked like SPR_DrawHoles. */
	ref.dllFuncs.GL_SetRenderMode( kRenderTransColor );
	SPR_DrawGeneric( frame, x, y, width, height, prc );
	ref.dllFuncs.GL_SetRenderMode( kRenderNormal );
#else
	SPR_DrawGeneric( frame, x, y, width, height, prc );
#endif
}

/*
=============
LocalPlayerInfo_ValueForKey

=============
*/
static const char *GAME_EXPORT LocalPlayerInfo_ValueForKey( const char* key )
{
	return Info_ValueForKey( cls.userinfo, key );
}

/*
=============
pfnVGUI2DrawCharacter

=============
*/
static int GAME_EXPORT pfnVGUI2DrawCharacter( int x, int y, int number, unsigned int font )
{
	return pfnDrawCharacter( x, y, number, 255, 255, 255 );
}

/*
=============
pfnVGUI2DrawCharacterAdditive

=============
*/
static int GAME_EXPORT pfnVGUI2DrawCharacterAdditive( int x, int y, int ch, int r, int g, int b, unsigned int font )
{
	return pfnDrawCharacter( x, y, ch, r, g, b );
}

/*
=============
pfnDrawString

=============
*/
static int GAME_EXPORT pfnDrawString( int x, int y, const char *str, int r, int g, int b )
{
	GC_HUD_CALL( "DrawString x=%d y=%d", x, y );
	rgba_t color = { r, g, b, 255 };
	int flags = FONT_DRAW_HUD | FONT_DRAW_NOLF;

	if( hud_utf8.value )
		SetBits( flags, FONT_DRAW_UTF8 );

	return CL_DrawString( x, y, str, color, &cls.creditsFont, flags );
}

/*
=============
pfnDrawStringReverse

=============
*/
static int GAME_EXPORT pfnDrawStringReverse( int x, int y, const char *str, int r, int g, int b )
{
	GC_HUD_CALL( "DrawStringReverse x=%d y=%d", x, y );
	rgba_t color = { r, g, b, 255 };
	int flags = FONT_DRAW_HUD | FONT_DRAW_NOLF;

	if( hud_utf8.value )
		SetBits( flags, FONT_DRAW_UTF8 );

	int width;
	CL_DrawStringLen( &cls.creditsFont, str, &width, NULL, flags );

	x -= width;

	return CL_DrawString( x, y, str, color, &cls.creditsFont, flags );
}

/*
=============
GetCareerGameInterface

=============
*/
static void *GAME_EXPORT GetCareerGameInterface( void )
{
	Msg( "^1Career GameInterface called!\n" );
	return NULL;
}

/*
=============
pfnPlaySoundVoiceByName

=============
*/
static void GAME_EXPORT pfnPlaySoundVoiceByName( char *filename, float volume, int pitch )
{
	int hSound = S_RegisterSound( filename );

	S_StartSound( NULL, cl.viewentity, CHAN_NETWORKVOICE_END + 1, hSound, volume, 1.0, pitch, SND_STOP_LOOPING );
}

/*
=============
pfnMP3_InitStream

=============
*/
static void GAME_EXPORT pfnMP3_InitStream( char *filename, int looping )
{
	if( !filename )
	{
		S_StopBackgroundTrack();
		return;
	}

	if( looping )
	{
		S_StartBackgroundTrack( filename, filename, 0, false );
	}
	else
	{
		S_StartBackgroundTrack( filename, NULL, 0, false );
	}
}

/*
=============
pfnPlaySoundByNameAtPitch

=============
*/
static void GAME_EXPORT pfnPlaySoundByNameAtPitch( char *filename, float volume, int pitch )
{
	int hSound = S_RegisterSound( filename );
	S_StartSound( NULL, cl.viewentity, CHAN_ITEM, hSound, volume, 1.0, pitch, SND_STOP_LOOPING );
}

/*
=============
pfnFillRGBABlend

=============
*/
static void GAME_EXPORT CL_FillRGBABlend( int x, int y, int w, int h, int r, int g, int b, int a )
{
	GC_HUD_CALL( "FillRGBABlend x=%d y=%d w=%d h=%d", x, y, w, h );
	float x_ = x, y_ = y, w_ = w, h_ = h;

	r = bound( 0, r, 255 );
	g = bound( 0, g, 255 );
	b = bound( 0, b, 255 );
	a = bound( 0, a, 255 );

	SPR_AdjustSize( &x_, &y_, &w_, &h_ );

	ref.dllFuncs.FillRGBA( kRenderTransTexture, x_, y_, w_, h_, r, g, b, a );
}

/*
=============
pfnGetAppID

=============
*/
static int GAME_EXPORT pfnGetAppID( void )
{
	return 70; // Half-Life AppID
}

/*
=============
pfnVguiWrap2_GetMouseDelta

TODO: implement
=============
*/
static void GAME_EXPORT pfnVguiWrap2_GetMouseDelta( int *x, int *y )
{
}

/*
=============
pfnParseFile

handle colon separately
=============
*/
static char *pfnParseFile( char *data, char *token )
{
	// GoldSrc uses 1024 byte tokens
	return COM_ParseFileSafe( data, token, 1024, PFILE_HANDLECOLON, NULL, NULL );
}

/*
=================
TriAPI implementation

=================
*/
/*
=================
TriRenderMode
=================
*/
void TriRenderMode( int mode )
{
	clgame.ds.renderMode = mode;
	ref.dllFuncs.TriRenderMode( mode );
}

/*
=================
TriColor4f
=================
*/
void TriColor4f( float r, float g, float b, float a )
{
	if( clgame.ds.renderMode == kRenderTransAlpha )
		ref.dllFuncs.Color4ub( r * 255.9f, g * 255.9f, b * 255.9f, a * 255.0f );
	else ref.dllFuncs.Color4f( r * a, g * a, b * a, 1.0 );

	clgame.ds.triRGBA[0] = r;
	clgame.ds.triRGBA[1] = g;
	clgame.ds.triRGBA[2] = b;
	clgame.ds.triRGBA[3] = a;
}

/*
=============
TriColor4ub
=============
*/
void TriColor4ub( byte r, byte g, byte b, byte a )
{
	clgame.ds.triRGBA[0] = r * (1.0f / 255.0f);
	clgame.ds.triRGBA[1] = g * (1.0f / 255.0f);
	clgame.ds.triRGBA[2] = b * (1.0f / 255.0f);
	clgame.ds.triRGBA[3] = a * (1.0f / 255.0f);

	ref.dllFuncs.Color4f( clgame.ds.triRGBA[0], clgame.ds.triRGBA[1], clgame.ds.triRGBA[2], 1.0f );
}

/*
=============
TriBrightness
=============
*/
void TriBrightness( float brightness )
{
	float r = clgame.ds.triRGBA[0] * clgame.ds.triRGBA[3] * brightness;
	float g = clgame.ds.triRGBA[1] * clgame.ds.triRGBA[3] * brightness;
	float b = clgame.ds.triRGBA[2] * clgame.ds.triRGBA[3] * brightness;

	ref.dllFuncs.Color4f( r, g, b, 1.0f );
}

/*
=============
TriCullFace
=============
*/
void TriCullFace( TRICULLSTYLE style )
{
	clgame.ds.cullMode = style;
	ref.dllFuncs.CullFace( style );
}

/*
=============
TriWorldToScreen
convert world coordinates (x,y,z) into screen (x, y)
=============
*/
int TriWorldToScreen( const float *world, float *screen )
{
	return ref.dllFuncs.WorldToScreen( world, screen );
}

/*
=============
TriBoxInPVS

check box in pvs (absmin, absmax)
=============
*/
int TriBoxInPVS( float *mins, float *maxs )
{
	return Mod_BoxVisible( mins, maxs, ref.dllFuncs.Mod_GetCurrentVis( ));
}

/*
=============
TriLightAtPoint
NOTE: dlights are ignored
=============
*/
void TriLightAtPoint( float *pos, float *value )
{
	if( !pos || !value ) return;

	colorVec vLightColor = ref.dllFuncs.R_LightPoint( pos );

	value[0] = vLightColor.r;
	value[1] = vLightColor.g;
	value[2] = vLightColor.b;
}

/*
=============
TriColor4fRendermode
Heavy legacy of Quake...
=============
*/
void TriColor4fRendermode( float r, float g, float b, float a, int rendermode )
{
	if( rendermode == kRenderTransAlpha )
	{
		clgame.ds.triRGBA[3] = a / 255.0f;
		ref.dllFuncs.Color4f( r, g, b, a );
	}
	else ref.dllFuncs.Color4f( r * a, g * a, b * a, 1.0f );
}


/*
=============
TriSpriteTexture

bind current texture
=============
*/
int TriSpriteTexture( model_t *pSpriteModel, int frame )
{
	int gl_texturenum = R_GetSpriteTexture( pSpriteModel, frame );

	if( gl_texturenum <= 0 )
		return 0;

	ref.dllFuncs.GL_Bind( XASH_TEXTURE0, gl_texturenum );

	return 1;
}

/*
=================
DemoApi implementation

=================
*/
/*
=================
Demo_IsTimeDemo

=================
*/
static int GAME_EXPORT Demo_IsTimeDemo( void )
{
	return cls.timedemo;
}

/*
=================
NetworkApi implementation

=================
*/
/*
=================
NetAPI_InitNetworking

=================
*/
static void GAME_EXPORT NetAPI_InitNetworking( void )
{
	NET_Config( true, false ); // allow remote
}

/*
=================
NetAPI_InitNetworking

=================
*/
static void GAME_EXPORT NetAPI_Status( net_status_t *status )
{
	qboolean	connected = false;
	int	packet_loss = 0;

	Assert( status != NULL );

	if( cls.state > ca_disconnected && cls.state != ca_cinematic )
		connected = true;

	if( cls.state == ca_active )
		packet_loss = bound( 0, (int)cls.packet_loss, 100 );

	status->connected = connected;
	status->connection_time = (connected) ? (host.realtime - cls.netchan.connect_time) : 0.0;
	status->latency = (connected) ? cl.frames[cl.parsecountmod].latency : 0.0;
	status->remote_address = cls.netchan.remote_address;
	status->packet_loss = packet_loss;
	NET_GetLocalAddress( &status->local_address, NULL ); // NetAPI doesn't know about IPv6
	status->rate = rate.value;
}

/*
=================
NetAPI_SendRequest

=================
*/
static void GAME_EXPORT NetAPI_SendRequest( int context, int request, int flags, double timeout, netadr_t *remote_address, net_api_response_func_t response )
{
	if( !response )
	{
		Con_DPrintf( S_ERROR "%s: no callback specified for request with context %i!\n", __func__, context );
		return;
	}

	// FIXME: call pfnFunc and tell client.dll about errors?

	if( NET_NetadrType( remote_address ) == NA_IPX || NET_NetadrType( remote_address ) == NA_BROADCAST_IPX )
		return; // IPX no longer support

	switch( request )
	{
	case NETAPI_REQUEST_SERVERLIST:
		return; // no support for server list requests
	case NETAPI_REQUEST_PING:
	case NETAPI_REQUEST_RULES:
	case NETAPI_REQUEST_PLAYERS:
	case NETAPI_REQUEST_DETAILS:
		break;
	default:
		Con_Printf( S_ERROR "%s: unknown request type %d, context %i\n", __func__, request, context );
		return;
	}

	// find a free request
	net_request_t *nr = NULL, *oldest_nr = NULL;
	int i;
	double max_timeout = 0;
	for( i = 0; i < ARRAYSIZE( clgame.net_requests ); i++ )
	{
		nr = &clgame.net_requests[i];

		if(( host.realtime - nr->timesend ) > max_timeout )
		{
			max_timeout = host.realtime - nr->timesend;
			oldest_nr = nr;
		}

		if( !nr->pfnFunc )
			break;
	}

	if( i == ARRAYSIZE( clgame.net_requests ))
	{
		// no free requests? use oldest
		nr = oldest_nr;
	}

	if( !nr )
	{
		Con_Printf( S_ERROR "%s: no free requests\n", __func__ );
		return;
	}

	// clear slot
	memset( nr, 0, sizeof( *nr ));

	// create a new request
	nr->timesend = host.realtime;
	nr->timeout = nr->timesend + timeout;
	nr->pfnFunc = response;
	nr->resp.context = context;
	nr->resp.type = request;
	nr->resp.remote_address = *remote_address;
	nr->flags = flags;
	nr->challenge = -1;

	if( !CL_NetRequestSend( nr ))
		Con_Printf( S_ERROR "%s: failed to send net request for type %d with context %i\n", __func__, request, context );
}

/*
=================
NetAPI_CancelRequest

=================
*/
static void GAME_EXPORT NetAPI_CancelRequest( int context )
{
	// find a specified request
	for( int i = 0; i < ARRAYSIZE( clgame.net_requests ); i++ )
	{
		net_request_t *nr = &clgame.net_requests[i];

		if( clgame.net_requests[i].resp.context == context )
		{
			if( nr->pfnFunc )
			{
				SetBits( nr->resp.error, NET_ERROR_TIMEOUT );
				nr->resp.ping = host.realtime - nr->timesend;
				nr->pfnFunc( &nr->resp );
			}

			memset( &clgame.net_requests[i], 0, sizeof( net_request_t ));
			break;
		}
	}
}

/*
=================
NetAPI_CancelAllRequests

=================
*/
void GAME_EXPORT NetAPI_CancelAllRequests( void )
{
	// tell the user about cancel
	for( int i = 0; i < ARRAYSIZE( clgame.net_requests ); i++ )
	{
		net_request_t *nr = &clgame.net_requests[i];
		if( !nr->pfnFunc ) continue;	// not used
		SetBits( nr->resp.error, NET_ERROR_TIMEOUT );
		nr->resp.ping = host.realtime - nr->timesend;
		nr->pfnFunc( &nr->resp );
	}

	memset( clgame.net_requests, 0, sizeof( clgame.net_requests ));
}

/*
=================
NetAPI_AdrToString

=================
*/
static const char *NetAPI_AdrToString( netadr_t *a )
{
	return NET_AdrToString( *a );
}

/*
=================
NetAPI_CompareAdr

=================
*/
static int GAME_EXPORT NetAPI_CompareAdr( netadr_t *a, netadr_t *b )
{
	return NET_CompareAdr( *a, *b );
}

/*
=================
NetAPI_RemoveKey

=================
*/
static void GAME_EXPORT NetAPI_RemoveKey( char *s, const char *key )
{
	Info_RemoveKey( s, key );
}

/*
=================
NetAPI_SetValueForKey

=================
*/
static void GAME_EXPORT NetAPI_SetValueForKey( char *s, const char *key, const char *value, int maxsize )
{
	if( key[0] == '*' ) return;
	Info_SetValueForStarKey( s, key, value, maxsize );
}


/*
=================
IVoiceTweak implementation

TODO: implement
=================
*/
/*
=================
Voice_StartVoiceTweakMode

=================
*/
static int GAME_EXPORT Voice_StartVoiceTweakMode( void )
{
	return 0;
}

/*
=================
Voice_EndVoiceTweakMode

=================
*/
static void GAME_EXPORT Voice_EndVoiceTweakMode( void )
{
}

/*
=================
Voice_SetControlFloat

=================
*/
static void GAME_EXPORT Voice_SetControlFloat( VoiceTweakControl iControl, float value )
{
}

/*
=================
Voice_GetControlFloat

=================
*/
static float GAME_EXPORT Voice_GetControlFloat( VoiceTweakControl iControl )
{
	return 1.0f;
}

static void GAME_EXPORT VGui_ViewportPaintBackground( int extents[4] )
{
	// stub
}

static cvar_t* GAME_EXPORT CL_CvarGetPointer( const char *szVarName )
{
	GC_HUD_CALL( "CvarGetPointer %s", szVarName ? szVarName : "(null)" );
	cvar_t *result = (cvar_t *)Cvar_FindVar( szVarName );

#if XASH_GAMECUBE
	/* The built-in GameCube client can reach HUD_VidInit while the static GX
	 * renderer is still completing its low-memory handoff.  On that route the
	 * renderer-owned quality cvar may not yet be visible to the client DLL.
	 * The retail HUD dereferences the returned pointer, so create the engine
	 * cvar here instead of returning NULL and stranding the first world frame
	 * after it has already been rendered. */
	if( !result && szVarName && !Q_stricmp( szVarName, "gc_quality" ))
		result = (cvar_t *)Cvar_Get( "gc_quality", "0", FCVAR_ARCHIVE,
			"GameCube quality profile: 0=playable/low-mem, 1=standard, 2=high" );
#endif

	if( !result )
		Con_DPrintf( S_WARN "%s: client tried to get non-existent cvar \"%s\"\n", __func__, szVarName );
	
	return result;
}

// shared between client and server
triangleapi_t gTriApi;

static efx_api_t gEfxApi =
{
	R_AllocParticle,
	R_BlobExplosion,
	R_Blood,
	R_BloodSprite,
	R_BloodStream,
	R_BreakModel,
	R_Bubbles,
	R_BubbleTrail,
	R_BulletImpactParticles,
	R_EntityParticles,
	R_Explosion,
	R_FizzEffect,
	R_FireField,
	R_FlickerParticles,
	R_FunnelSprite,
	R_Implosion,
	R_LargeFunnel,
	R_LavaSplash,
	R_MultiGunshot,
	R_MuzzleFlash,
	R_ParticleBox,
	R_ParticleBurst,
	R_ParticleExplosion,
	R_ParticleExplosion2,
	R_ParticleLine,
	R_PlayerSprites,
	R_Projectile,
	R_RicochetSound,
	R_RicochetSprite,
	R_RocketFlare,
	R_RocketTrail,
	R_RunParticleEffect,
	R_ShowLine,
	R_SparkEffect,
	R_SparkShower,
	R_SparkStreaks,
	R_Spray,
	R_Sprite_Explode,
	R_Sprite_Smoke,
	R_Sprite_Spray,
	R_Sprite_Trail,
	R_Sprite_WallPuff,
	R_StreakSplash,
	R_TracerEffect,
	R_UserTracerParticle,
	R_TracerParticles,
	R_TeleportSplash,
	R_TempSphereModel,
	R_TempModel,
	R_DefaultSprite,
	R_TempSprite,
	CL_DecalIndex,
	CL_DecalIndexFromName,
	CL_DecalShoot,
	R_AttachTentToPlayer,
	R_KillAttachedTents,
	R_BeamCirclePoints,
	R_BeamEntPoint,
	R_BeamEnts,
	R_BeamFollow,
	R_BeamKill,
	R_BeamLightning,
	R_BeamPoints,
	R_BeamRing,
	CL_AllocDlight,
	CL_AllocElight,
	CL_TempEntAlloc,
	CL_TempEntAllocNoModel,
	CL_TempEntAllocHigh,
	CL_TempEntAllocCustom,
	R_GetPackedColor,
	R_LookupColor,
	CL_DecalRemoveAll,
	CL_FireCustomDecal,
};

static event_api_t gEventApi =
{
	EVENT_API_VERSION,
	pfnPlaySound,
	S_StopSound,
	CL_FindModelIndex,
	pfnIsLocal,
	pfnLocalPlayerDucking,
	pfnLocalPlayerViewheight,
	pfnLocalPlayerBounds,
	pfnIndexFromTrace,
	pfnGetPhysent,
	CL_SetUpPlayerPrediction,
	CL_PushPMStates,
	CL_PopPMStates,
	CL_SetSolidPlayers,
	CL_SetTraceHull,
	CL_PlayerTrace,
	CL_WeaponAnim,
	pfnPrecacheEvent,
	CL_PlaybackEvent,
	PM_CL_TraceTexture,
	pfnStopAllSounds,
	pfnKillEvents,
	CL_PlayerTraceExt,		// Xash3D added
	CL_SoundFromIndex,
	pfnTraceSurface,
	pfnGetMoveVars,
	CL_VisTraceLine,
	pfnGetVisent,
	CL_TestLine,
	CL_PushTraceBounds,
	CL_PopTraceBounds,
};

static demo_api_t gDemoApi =
{
	(void *)CL_IsRecordDemo,
	(void *)CL_IsPlaybackDemo,
	Demo_IsTimeDemo,
	CL_WriteDemoUserMessage,
};

net_api_t gNetApi =
{
	NetAPI_InitNetworking,
	NetAPI_Status,
	NetAPI_SendRequest,
	NetAPI_CancelRequest,
	NetAPI_CancelAllRequests,
	NetAPI_AdrToString,
	NetAPI_CompareAdr,
	(void *)NET_StringToAdr,
	Info_ValueForKey,
	NetAPI_RemoveKey,
	NetAPI_SetValueForKey,
};

static IVoiceTweak gVoiceApi =
{
	Voice_StartVoiceTweakMode,
	Voice_EndVoiceTweakMode,
	Voice_SetControlFloat,
	Voice_GetControlFloat,
};

#if XASH_GAMECUBE
static float GC_HudCvarValue( const char *name )
{
	GC_HUD_CALL( "CvarValue %s", name ? name : "(null)" );
	return Cvar_VariableValue( name );
}

static const char *GC_HudCvarString( const char *name )
{
	GC_HUD_CALL( "CvarString %s", name ? name : "(null)" );
	return Cvar_VariableString( name );
}
#define CL_HUD_CVAR_VALUE GC_HudCvarValue
#define CL_HUD_CVAR_STRING GC_HudCvarString
#else
#define CL_HUD_CVAR_VALUE Cvar_VariableValue
#define CL_HUD_CVAR_STRING Cvar_VariableString
#endif

// engine callbacks
static cl_enginefunc_t gEngfuncs =
{
	pfnSPR_Load,
	pfnSPR_Frames,
	pfnSPR_Height,
	pfnSPR_Width,
	pfnSPR_Set,
	pfnSPR_Draw,
	pfnSPR_DrawHoles,
	pfnSPR_DrawAdditive,
	SPR_EnableScissor,
	SPR_DisableScissor,
	SPR_GetList,
	CL_FillRGBA,
	CL_GetScreenInfo,
	pfnSetCrosshair,
	pfnCvar_RegisterClientVariable,
	CL_HUD_CVAR_VALUE,
	CL_HUD_CVAR_STRING,
	Cmd_AddClientCommand,
	pfnHookUserMsg,
	pfnServerCmd,
	pfnClientCmd,
	pfnGetPlayerInfo,
	pfnPlaySoundByName,
	pfnPlaySoundByIndex,
	AngleVectors,
	CL_TextMessageGet,
	pfnDrawCharacter,
	pfnDrawConsoleString,
	pfnDrawSetTextColor,
	pfnDrawConsoleStringLen,
	pfnConsolePrint,
	pfnCenterPrint,
	pfnGetWindowCenterX,
	pfnGetWindowCenterY,
	pfnGetViewAngles,
	pfnSetViewAngles,
	CL_GetMaxClients,
	Cvar_SetValue,
	Cmd_Argc,
	Cmd_Argv,
	Con_Printf,
	Con_DPrintf,
	Con_NPrintf,
	Con_NXPrintf,
	pfnPhysInfo_ValueForKey,
	pfnServerInfo_ValueForKey,
	pfnGetClientMaxspeed,
	COM_CheckParm,
	Key_Event,
	Platform_GetMousePos,
	pfnIsNoClipping,
	CL_GetLocalPlayer,
	CL_GetViewModel,
	CL_GetEntityByIndex,
	pfnGetClientTime,
	pfnCalcShake,
	pfnApplyShake,
	PM_CL_PointContents,
	CL_WaterEntity,
	PM_CL_TraceLine,
	CL_LoadModel,
	CL_AddEntity,
	CL_GetSpritePointer,
	pfnPlaySoundByNameAtLocation,
	pfnPrecacheEvent,
	CL_PlaybackEvent,
	CL_WeaponAnim,
	COM_RandomFloat,
	COM_RandomLong,
	pfnHookEvent,
	Con_Visible,
	pfnGetGameDirectory,
	CL_CvarGetPointer,
	Key_LookupBinding,
	pfnGetLevelName,
	pfnGetScreenFade,
	pfnSetScreenFade,
	VGui_GetPanel,
	VGui_ViewportPaintBackground,
	COM_LoadFile,
	pfnParseFile,
	COM_FreeFile,
	&gTriApi,
	&gEfxApi,
	&gEventApi,
	&gDemoApi,
	&gNetApi,
	&gVoiceApi,
	pfnIsSpectateOnly,
	pfnLoadMapSprite,
	COM_AddAppDirectoryToSearchPath,
	COM_ExpandFilename,
	PlayerInfo_ValueForKey,
	PlayerInfo_SetValueForKey,
	pfnGetPlayerUniqueID,
	pfnGetTrackerIDForPlayer,
	pfnGetPlayerForTrackerID,
	pfnServerCmdUnreliable,
	pfnGetMousePos,
	Platform_SetMousePos,
	pfnSetMouseEnable,
	Cvar_GetList,
	(void*)Cmd_GetFirstFunctionHandle,
	(void*)Cmd_GetNextFunctionHandle,
	(void*)Cmd_GetName,
	pfnGetClientOldTime,
	pfnGetGravity,
	CL_ModelHandle,
	pfnEnableTexSort,
	pfnSetLightmapColor,
	pfnSetLightmapScale,
	pfnSequenceGet,
	pfnSPR_DrawGeneric,
	pfnSequencePickSentence,
	pfnDrawString,
	pfnDrawStringReverse,
	LocalPlayerInfo_ValueForKey,
	pfnVGUI2DrawCharacter,
	pfnVGUI2DrawCharacterAdditive,
	Sound_GetApproxWavePlayLen,
	GetCareerGameInterface,
	Cvar_Set,
	pfnIsCareerMatch,
	pfnPlaySoundVoiceByName,
	pfnMP3_InitStream,
	Sys_DoubleTime,
	pfnProcessTutorMessageDecayBuffer,
	pfnConstructTutorMessageDecayBuffer,
	pfnResetTutorMessageDecayData,
	pfnPlaySoundByNameAtPitch,
	CL_FillRGBABlend,
	pfnGetAppID,
	Cmd_AliasGetList,
	pfnVguiWrap2_GetMouseDelta,
	pfnFilteredClientCmd
};

void CL_UnloadProgs( void )
{
	if( !clgame.hInstance ) return;

	CL_FreeEdicts();
	CL_FreeTempEnts();
	CL_FreeViewBeams();
	CL_FreeParticles();
	CL_ClearAllRemaps();
	Mod_ClearUserData();

	// NOTE: HLFX 0.5 has strange bug: hanging on exit if no map was loaded
	if( Q_stricmp( GI->gamefolder, "hlfx" ) || GI->version != 0.5f )
		clgame.dllFuncs.pfnShutdown();

	// if vgui_support API was provided by the client library, it must be
	// shut down before the library is unloaded, regardless of what gameinfo says
	if( VGui_IsProvidedByClientDll( ))
		VGui_Shutdown();

	Cvar_DirectFullSet( &cl_background, "0", FCVAR_READ_ONLY );
	Cvar_FullSet( "host_clientloaded", "0", FCVAR_READ_ONLY );

	Cvar_Unlink( FCVAR_CLIENTDLL );
	Cmd_Unlink( CMD_CLIENTDLL );

	COM_FreeLibrary( clgame.hInstance );
	Mem_FreePool( &cls.mempool );
	Mem_FreePool( &clgame.mempool );
#if XASH_GAMECUBE
	gc_sprite_list_pool = gc_sprite_list_pool_storage;
	gc_sprite_list_pool_used = 0;
	gc_sprite_list_pool_capacity = 0;
#endif
	memset( &clgame, 0, sizeof( clgame ));
}

static model_t *pfnStudio_Mod_ForName( const char *name, int crash )
{
	return Mod_ForName( name, crash, false );
}

static void *pfnStudio_Mod_Extradata( model_t *mod )
{
	return Mod_StudioExtradata( mod );
}

static void pfnStudio_GetAliasScale( float *x, float *y )
{
	if( x ) *x = 1.0f;
	if( y ) *y = 1.0f;
}

static float ***pfnStudio_GetAliasTransform( void )
{
	return NULL;
}

static model_t *pfnStudio_GetChromeSprite( void )
{
	return cl_sprite_shell;
}

static int pfnStudio_IsHardware( void )
{
	return 1;
}

#if XASH_GAMECUBE
/* The client DLL's studio renderer asks for a sequence's animation here when its seqgroup file is an animation pack. */
void *R_StudioGetAnim( studiohdr_t *m_pStudioHeader, model_t *m_pSubModel, mstudioseqdesc_t *pseqdesc );

static void *pfnStudio_GCGetAnim( void *phdr, void *submodel, void *pseqdesc )
{
	return R_StudioGetAnim( (studiohdr_t *)phdr, (model_t *)submodel, (mstudioseqdesc_t *)pseqdesc );
}
#endif

/* The studio renderer asks for a player's weapon model by index (StudioDrawPlayer, pplayer->weaponmodel). On the GameCube the bots' third-person
 * weapon models (p_enfield.mdl, ...) are named in the model table but never loaded, because nothing client side references them: the header
 * came back NULL and StudioMergeBones read through it (a guest data fault that froze the match). Load such a model on demand, once, into
 * the studio arena (never the heap), and let the DLL's own check skip the weapon if that fails. */
#if XASH_GAMECUBE
extern const char *CL_GCServerModelName( int modelindex );
static model_t *CL_GCStudioModelByIndex( int modelindex )
{
	static const model_t *tried[32];
	static int ntried;
	model_t *m = CL_ModelHandle( modelindex );
	int i;

	/* The client's own table has no entry for a model the server precached late (the last index of the weapon set): look it up by the
	 * server's name, which finds the resident model without a disc read and fills the slot. */
	if( !m && modelindex > 0 && modelindex < MAX_MODELS && CL_GCServerModelName( modelindex )
		&& Q_stristr( CL_GCServerModelName( modelindex ), ".mdl" ))
	{
		m = Mod_ForName( CL_GCServerModelName( modelindex ), false, false );
		if( m )
		{
			cl.models[modelindex] = m;
			Con_Reportf( "Xash3D GameCube: client model slot %d filled from the server table: %s (%s)\n", modelindex, m->name,
				m->cache.data ? "resident" : "not loaded" );
		}
		return m;
	}
	if( !m || m->cache.data || !m->name[0] || !Q_stristr( m->name, ".mdl" ))
		return m;
	for( i = 0; i < ntried; i++ )
		if( tried[i] == m )
			return m;
	if( ntried < (int)ARRAYSIZE( tried ))
		tried[ntried++] = m;
	{
		model_t *loaded = Mod_ForName( m->name, false, false );

		Con_Reportf( "Xash3D GameCube: weapon model %d %s loaded on demand: %s\n", modelindex, m->name,
			loaded && loaded->cache.data ? "ok" : "failed" );
		if( loaded )
			m = loaded;
	}
	return m;
}
#else
#define CL_GCStudioModelByIndex CL_ModelHandle
#endif

static engine_studio_api_t gStudioAPI =
{
	.Mem_Calloc              = Mod_Calloc,
	.Cache_Check             = Mod_CacheCheck,
	.LoadCacheFile           = Mod_LoadCacheFile,
	.Mod_ForName             = pfnStudio_Mod_ForName,
	.Mod_Extradata           = pfnStudio_Mod_Extradata,
	.GetModelByIndex         = CL_GCStudioModelByIndex,
	.GetCvar                 = CL_CvarGetPointer,
	.GetChromeSprite         = pfnStudio_GetChromeSprite,
	.GetAliasScale           = pfnStudio_GetAliasScale,
	.StudioGetAliasTransform = pfnStudio_GetAliasTransform,
	.GetViewEntity           = CL_GetViewModel,
	.IsHardware              = pfnStudio_IsHardware,
#if XASH_GAMECUBE
	.GCGetAnim               = pfnStudio_GCGetAnim,
#endif
};

static void CL_InitStudioAPI( void )
{
	static r_studio_interface_t gDefaultStudioDraw;

	if( !ref.dllFuncs.R_StudioFillAPI( &gStudioAPI, &gDefaultStudioDraw ))
		return;

	r_studio_interface_t *pStudioDraw = &gDefaultStudioDraw;

	if( clgame.dllFuncs.pfnGetStudioModelInterface )
		clgame.dllFuncs.pfnGetStudioModelInterface( STUDIO_INTERFACE_VERSION, &pStudioDraw, &gStudioAPI );

	ref.dllFuncs.R_StudioSetDrawInterface( pStudioDraw );
}

#if XASH_SDL == 3
typedef struct
{
	uint8_t major;
	uint8_t minor;
	uint8_t patch;
} sdl2_version_t;

typedef void (*pfnSDL2_GetVersion_t)( sdl2_version_t *ver );

// TODO: drop this once we ship an SDL2 shim that forwards into SDL3
static void CL_CheckLoadedSDL2( const char *name )
{
	pfnSDL2_GetVersion_t pfnGetVersion = COM_GetProcAddressFromDependency( clgame.hInstance, CLIENT_SDL2_LIBRARY, "SDL_GetVersion" );
	sdl2_version_t ver = { 0 };

	if( !pfnGetVersion )
		Sys_Error( "%s depends on " CLIENT_SDL2_LIBRARY " but the engine can't tell which SDL2 got loaded next to its SDL3.\nRun an SDL2 build of the engine to play this game.", name );

	pfnGetVersion( &ver );

	// sdl2-compat deliberately reports a patch level far above any real SDL2 release so applications can tell it apart
	if( ver.patch < 50 )
		Sys_Error( "%s loaded SDL2 %u.%u.%u next to the engine's SDL3, two SDL major versions can't share a process.\nRun an SDL2 build of the engine to play this game.", name, ver.major, ver.minor, ver.patch );

	Con_Printf( S_WARN "%s runs through sdl2-compat %u.%u.%u. This setup is unsupported and prone to bugs, use an SDL2 build of the engine if something misbehaves.\n", name, ver.major, ver.minor, ver.patch );
}
#endif // XASH_SDL == 3

qboolean CL_LoadProgs( const char *name )
{
	static playermove_t		gpMove;
	CL_EXPORT_FUNCS	GetClientAPI; // single export
	qboolean valid_single_export = false;
	qboolean missed_exports = false;
	qboolean try_internal_vgui_support = GI->internal_vgui_support;
#if XASH_GAMECUBE
	qboolean skip_vgui = true;
#endif

	if( clgame.hInstance ) CL_UnloadProgs();

#if ( XASH_WIN32 && !XASH_64BIT ) || XASH_SDL == 3
	const qboolean uses_sdl2 = COM_CheckLibraryDirectDependency( name, CLIENT_SDL2_LIBRARY, false );
#endif

	// a1ba: we need to check if client.dll has direct dependency on SDL2
	// and if so, disable relative mouse mode
#if XASH_WIN32 && !XASH_64BIT
	clgame.client_dll_uses_sdl = uses_sdl2;
	Con_Printf( S_NOTE "%s uses %s for mouse input\n", name, uses_sdl2 ? "SDL2" : "Windows API" );
#endif

	// initialize PlayerMove
	clgame.pmove = &gpMove;

	cls.mempool = Mem_AllocPool( "Client Static Pool" );
	clgame.mempool = Mem_AllocPool( "Client Edicts Zone" );
	#if XASH_GAMECUBE
	gc_sprite_list_pool_capacity = GC_SPRITE_LIST_POOL_ENTRIES;
	gc_sprite_list_pool_used = 0;
	memset( gc_sprite_list_pool_storage, 0, sizeof( gc_sprite_list_pool_storage ));
	Con_Reportf( "Xash3D GameCube: client sprite list pool entries=%d bytes=%u (static)\n",
		gc_sprite_list_pool_capacity,
		(unsigned)sizeof( gc_sprite_list_pool_storage ));
	#endif
	clgame.entities = NULL;

	// NOTE: important stuff!
	// vgui must startup BEFORE loading client.dll to avoid get error ERROR_NOACESS during LoadLibrary
#if XASH_GAMECUBE
	if( skip_vgui )
	{
		try_internal_vgui_support = false;
		Con_Reportf( "Xash3D GameCube: VGUI probe skipped\n" );
	}
	else
#endif
	if( !try_internal_vgui_support && VGui_LoadProgs( NULL ))
		VGui_Startup( NULL, refState.width, refState.height );
	else
		try_internal_vgui_support = true; // we failed to load vgui_support, but let's probe client.dll for support anyway

#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client library load begin\n" );
#endif
	clgame.hInstance = COM_LoadLibrary( name, false, false );
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client library load returned\n" );
#endif

	if( !clgame.hInstance )
	{
#if XASH_SDL == 3
		if( uses_sdl2 )
			COM_PushLibraryError( "The client library needs " CLIENT_SDL2_LIBRARY " which this SDL3 build of the engine doesn't ship. Install sdl2-compat or run an SDL2 build of the engine." );
#endif
		return false;
	}

#if XASH_SDL == 3
	if( uses_sdl2 )
		CL_CheckLoadedSDL2( name );
#endif

	// delayed vgui initialization for internal support
#if XASH_GAMECUBE
	if( !skip_vgui )
#endif
	if( try_internal_vgui_support && VGui_LoadProgs( clgame.hInstance ))
		VGui_Startup( NULL, refState.width, refState.height );

	// clear exports
	ClearExports( cdll_exports, ARRAYSIZE( cdll_exports ));

	// trying to get single export
	if(( GetClientAPI = COM_GetProcAddress( clgame.hInstance, "GetClientAPI" )) != NULL )
	{
		Con_Reportf( "%s: found single callback export\n", __func__ );

		// trying to fill interface now
		GetClientAPI( &clgame.dllFuncs );
	}
	else if(( GetClientAPI = COM_GetProcAddress( clgame.hInstance, "F" )) != NULL )
	{
		Con_Reportf( "%s: found single callback export (secured client dlls)\n", __func__ );

		// trying to fill interface now
		CL_GetSecuredClientAPI( GetClientAPI );
	}

	if( GetClientAPI != NULL ) // check critical functions again
		valid_single_export = ValidateExports( cdll_exports, ARRAYSIZE( cdll_exports ));

	for( int i = 0; i < ARRAYSIZE( cdll_exports ); i++ )
	{
		if( *(cdll_exports[i].func) != NULL )
			continue; // already got through 'F' or 'GetClientAPI'

		// functions are cleared before all the extensions are evaluated
		if(( *(cdll_exports[i].func) = (void *)COM_GetProcAddress( clgame.hInstance, cdll_exports[i].name )) == NULL )
		{
			Con_Reportf( S_ERROR "%s: failed to get address of %s proc\n", __func__, cdll_exports[i].name );

			// print all not found exports at once, for debug
			missed_exports = true;
		}
	}

	if( missed_exports )
	{
		if( clgame.dllFuncs.pfnInit && clgame.dllFuncs.pfnRedraw && clgame.dllFuncs.pfnReset && clgame.dllFuncs.pfnUpdateClientData && clgame.dllFuncs.pfnVidInit && clgame.dllFuncs.pfnInitialize )
			COM_PushLibraryError( "missing essential exports; outdated DLL!!!" );
		else
			COM_PushLibraryError( "missing essential exports" );

		COM_FreeLibrary( clgame.hInstance );
		clgame.hInstance = NULL;
		return false;
	}

	// it may be loaded through 'GetClientAPI' so we don't need to clear them
	if( !valid_single_export )
		ClearExports( cdll_new_exports, ARRAYSIZE( cdll_new_exports ));

	for( int i = 0; i < ARRAYSIZE( cdll_new_exports ); i++ )
	{
		if( *(cdll_new_exports[i].func) != NULL )
			continue; // already gott through 'F' or 'GetClientAPI'

		// functions are cleared before all the extensions are evaluated
		// NOTE: new exports can be missed without stop the engine
		if(( *(cdll_new_exports[i].func) = (void *)COM_GetProcAddress( clgame.hInstance, cdll_new_exports[i].name )) == NULL )
			Con_Reportf( S_WARN "%s: failed to get address of %s proc\n", __func__, cdll_new_exports[i].name );
	}

	Con_Reportf( "Xash3D GameCube: client pfnInitialize begin\n" );
	if( !clgame.dllFuncs.pfnInitialize( &gEngfuncs, CLDLL_INTERFACE_VERSION ))
	{
		COM_PushLibraryError( "can't init client API" );
		COM_FreeLibrary( clgame.hInstance );
		Con_Reportf( "%s: can't init client API\n", __func__ );
		clgame.hInstance = NULL;
		return false;
	}
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client pfnInitialize ready\n" );
#endif

	// let the support library know about the client library
	VGui_Startup( clgame.hInstance, refState.width, refState.height );

	Cvar_FullSet( "host_clientloaded", "1", FCVAR_READ_ONLY );

	clgame.maxRemapInfos = 0; // will be alloc on first call CL_InitEdicts();
	clgame.maxEntities = 2; // world + localclient (have valid entities not in game)

#if XASH_GAMECUBE
	/* -gcmap lean discs: FS_FileExists("media/cdaudio.txt") can stall DVD FST
	 * probes (c0a0e hung after pfnInitialize). Skip playlist on smoke routes. */
	if( Sys_CheckParm( "-nosound" ) || Sys_CheckParm( "-gcmap" ))
		Con_Reportf( "Xash3D GameCube: CD audio init skipped\n" );
	else
		CL_InitCDAudio( "media/cdaudio.txt" );
#else
	if( !Sys_CheckParm( "-nosound" ))
		CL_InitCDAudio( "media/cdaudio.txt" );
#endif
	if( Sys_CheckParm( "-nohud" ))
	{
#if XASH_GAMECUBE
		Con_Reportf( "Xash3D GameCube: optional client visuals skipped\n" );
#endif
	}
	else
	{
#if XASH_GAMECUBE
		CL_GameCubeApplySmokeClientBudgets();
		if( GC_MapLoadMemoryOpt())
		{
			/* Menu New Game runs the map's env_message credits (CR1..CR8 on
			 * c0a0); their text lives in titles.txt (~12 KiB). */
			if( GC_MenuRunsServer( ))
			{
				CL_InitTitles( "titles.txt" );
				Con_Reportf( "Xash3D GameCube: titles ready for menu New Game count=%d\n",
					clgame.numTitles );
			}
			else
				Con_Reportf( "Xash3D GameCube: titles init skipped for gcmap smoke route\n" );
			/* G291: tip-safe particle pool. G320: beam pool (budget 8) so
			 * additive env_beam/env_laser / lightning can allocate; tents stay off. */
			CL_InitParticles();
			CL_InitViewBeams();
			Con_Reportf( "Xash3D GameCube: transient client effects lean particles+beams\n" );
		}
		else
#endif
		{
			CL_InitTitles( "titles.txt" );
		#if XASH_GAMECUBE
			if( !cl.worldmodel )
			{
				/* Startup cinematic/menu has no world transient effects yet. */
				Con_Reportf( "Xash3D GameCube: transient client effects deferred until world\n" );
			}
			else
		#endif
			{
			CL_InitParticles( );
			CL_InitViewBeams( );
			CL_InitTempEnts( );
			}
		}

		if( !R_InitRenderAPI( ))	// Xash3D extension
			Con_Reportf( S_WARN "%s: couldn't get render API\n", __func__ );

		if( !Mobile_Init( )) // Xash3D FWGS extension: mobile interface
			Con_Reportf( S_WARN "%s: couldn't get mobility API\n", __func__ );
	}

	CL_InitEdicts( cl.maxclients );		// initailize local player and world
	CL_InitClientMove();	// initialize pm_shared
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client movement initialized\n" );
#endif

	// initialize game
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client callback begin heap=%s\n", Q_memprint( GC_MemHeapFreeBytes( )));
#endif
#if XASH_GAMECUBE
	{ void GC_MemPoolDelta( const char *what, qboolean begin ); GC_MemPoolDelta( "HUD_Init", true ); }
#endif
	clgame.dllFuncs.pfnInit();
#if XASH_GAMECUBE
	{ void GC_MemPoolDelta( const char *what, qboolean begin ); GC_MemPoolDelta( "HUD_Init", false ); }
	Con_Reportf( "Xash3D GameCube: client callback initialized heap=%s\n", Q_memprint( GC_MemHeapFreeBytes( )));
#endif
#if XASH_GAMECUBE
	{ extern void GC_CardApplyPending( void ); GC_CardApplyPending(); }
#endif

	CL_InitStudioAPI();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: studio API initialized\n" );
#endif
	S_InitSoundAPI();
#if XASH_GAMECUBE
	Con_Reportf( "Xash3D GameCube: client module ready\n" );
	GC_MemHeapMark( "client_module_ready" );
#endif

	return true;
}
