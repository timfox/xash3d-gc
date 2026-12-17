/*
gl_image.c - texture uploading and processing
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
#include <gccore.h>
#include "../../engine/platform/gamecube/mem_gamecube.h"
#endif

#if XASH_GAMECUBE
/* Keep small HUD/effect texture mips when the general MEM1 heap is fragmented.
 * A packed 64 KiB arena serves the same total capacity as the old eight 8 KiB
 * slots, but does not waste a full slot on each 1–2 KiB compass animation frame. */
#define GC_TINY_PIXELS_BYTES ( 64u * 1024u )
#define GC_TINY_PIXELS_UNITS ( GC_TINY_PIXELS_BYTES / 32u )
static byte gc_tiny_pixels[GC_TINY_PIXELS_BYTES] __attribute__((aligned(32)));
/* 0 free, 4 allocation head, 1 interior, 2 allocation tail, 3 one-unit block. */
static byte gc_tiny_pixels_map[GC_TINY_PIXELS_UNITS];

static byte *R_GCAllocTinyMip( size_t bytes )
{
	const size_t units = ( bytes + 31u ) / 32u;
	size_t start, i;

	if( !units || units > GC_TINY_PIXELS_UNITS )
		return NULL;
	for( start = 0; start + units <= GC_TINY_PIXELS_UNITS; start++ )
	{
		for( i = 0; i < units && gc_tiny_pixels_map[start + i] == 0; i++ )
			;
		if( i != units )
		{
			start += i;
			continue;
		}
		if( units == 1 )
			gc_tiny_pixels_map[start] = 3;
		else
		{
			gc_tiny_pixels_map[start] = 4;
			memset( gc_tiny_pixels_map + start + 1, 1, units - 2 );
			gc_tiny_pixels_map[start + units - 1] = 2;
		}
		memset( gc_tiny_pixels + start * 32u, 0, units * 32u );
		return gc_tiny_pixels + start * 32u;
	}
	return NULL;
}

static qboolean R_GCFreeTinyMip( void *ptr )
{
	const uintptr_t p = (uintptr_t)ptr;
	const uintptr_t base = (uintptr_t)gc_tiny_pixels;
	size_t start, i;

	if( !ptr || p < base || p - base >= sizeof( gc_tiny_pixels ) || ( p - base ) % 32u )
		return false;
	start = ( p - base ) / 32u;
	if( gc_tiny_pixels_map[start] == 3 )
	{
		gc_tiny_pixels_map[start] = 0;
		return true;
	}
	if( gc_tiny_pixels_map[start] != 4 )
		return false;
	for( i = start; i < GC_TINY_PIXELS_UNITS; i++ )
	{
		byte state = gc_tiny_pixels_map[i];
		gc_tiny_pixels_map[i] = 0;
		if( i > start && state == 2 )
			return true;
	}
	return false;
}
/* Late native studio skins can arrive after the compact studio arena has
 * become contiguous-full.  Keep a bounded overflow window for base planes;
 * this avoids pushing small skin allocations back through fragmented MEM1.
 * G381: scientistT+barneyT need ~343 KiB at a flat 96² cap. Keep 256 KiB
 * (384 KiB BSS tipped changelevel leafs / CapFaces) and adapt each upload
 * 96→64→48 so both companions fit. Skins must NOT live in gc_studio_bss —
 * Mod_GCStudioBssTrimLast rewinds that bump and was leaving ptexture indices
 * dangling into recycled slots (*gc_sky_proc). */
/* The skin window now lives at the top of the engine's shared studio region
 * (engine/common/model.c GC_STUDIO_BSS_BYTES): model files fill it from the
 * bottom, skins from the top, so each gets what the other leaves. */
byte *Mod_GCStudioSkinAlloc( size_t bytes );
void Mod_GCStudioSkinFree( void );
qboolean Mod_GCIsStudioSkin( const void *ptr );
size_t Mod_GCStudioSkinUsed( void );
size_t Mod_GCStudioSkinRemaining( void );
extern qboolean r_gc_studio_skins_in_arena;

size_t R_GCStudioSkinOverflowUsed( void )
{
	return Mod_GCStudioSkinUsed();
}

size_t R_GCStudioSkinOverflowCapacity( void )
{
	return Mod_GCStudioSkinUsed() + Mod_GCStudioSkinRemaining();
}

static pixel_t *R_GCAllocStudioSkinOverflow( image_t *tex, size_t bytes )
{
	byte *base;

	if( !r_gc_studio_skins_in_arena || bytes == 0 )
		return NULL;
	base = Mod_GCStudioSkinAlloc( bytes );	/* 32-byte aligned */
	if( !base )
		return NULL;
	tex->gc_pixels_base = base;
	return (pixel_t *)base;
}

static qboolean R_GCIsStudioSkinOverflow( const void *ptr )
{
	return Mod_GCIsStudioSkin( ptr );
}

/* Effect sprites (explosion, steam, blood, smoke) get their pixels from a
 * block of their own. In the shared heap they always lost: a DoD match uses
 * every free byte (view models, resident textures), so the sprites either
 * failed their free-heap gate or, when let in first, starved the grenade
 * view model skins. The block is filled while gc_sprite_effect_load is set
 * (engine/client/cl_sprite.c). */
/* 208 KiB: exactly the BSS this build gave up elsewhere (the Half-Life
 * changelevel entity fallback and the unused pool chain slots). Freed BSS that
 * went to the heap instead was taken at once by a third resident view model
 * and left the grenade hands without skins. */
/* Only the DoD build gave that BSS up, and only DoD fills the block. In the
 * Half-Life and Lost Coast builds the same 208 KiB came out of the heap
 * instead: Lost Coast could no longer load its map ("Could not load model
 * maps/d2_lostcoast.bsp"). There the block is a stub; every allocation
 * falls through to the heap as before. */
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
#define GC_FX_PIXELS_BYTES ( 208u * 1024u )
#else
#define GC_FX_PIXELS_BYTES 32u
#endif
#define GC_FX_PIXELS_ALLOCS 256
extern qboolean gc_sprite_effect_load;
static byte gc_fx_pixels[GC_FX_PIXELS_BYTES] __attribute__((aligned(32)));
static size_t gc_fx_pixels_used;
/* Offsets of the live allocations in address order; bit 31 marks one that was
 * freed while a later one is still live. The top rewinds over freed entries,
 * so the transient copies a sprite upload makes do not stay charged. */
static uint gc_fx_pixels_at[GC_FX_PIXELS_ALLOCS];
/* Bytes at the end of the block lent out as scratch (R_GCFxScratchAlloc). */
static size_t gc_fx_scratch;
static int gc_fx_pixels_count;
/* View model skins borrow the idle end of the block, filled from the top down
 * (R_GCAllocFxPixelsTop). Effects keep filling from the start, so a level
 * change that frees and reloads the effect sprites rewinds below the skins
 * instead of leaving holes under them. */
#define GC_FX_TOP_ALLOCS 64
#define GC_FX_TOP_RESERVE ( 64u * 1024u )	/* always left for effect sprites */
static size_t gc_fx_top_used;
static uint gc_fx_top_at[GC_FX_TOP_ALLOCS];
static int gc_fx_top_count;

static qboolean R_GCIsFxPixels( const void *ptr )
{
	return (const byte *)ptr >= gc_fx_pixels && (const byte *)ptr < gc_fx_pixels + GC_FX_PIXELS_BYTES;
}

static byte *R_GCAllocFxPixels( size_t bytes )
{
	const size_t need = ( bytes + 31u ) & ~(size_t)31u;
	byte *out;

	if( !gc_sprite_effect_load || bytes == 0 || gc_fx_pixels_count >= GC_FX_PIXELS_ALLOCS
		|| gc_fx_pixels_used + need + gc_fx_scratch + gc_fx_top_used > GC_FX_PIXELS_BYTES )
		return NULL;
	out = gc_fx_pixels + gc_fx_pixels_used;
	gc_fx_pixels_at[gc_fx_pixels_count++] = (uint)gc_fx_pixels_used;
	gc_fx_pixels_used += need;
	memset( out, 0, need );
	return out;
}

/* A view model skin in the bytes the effect sprites leave idle. The studio
 * skin window is full in a DoD match (448 bytes left) and the heap has no
 * 8 KiB in one piece, so half the view model skins fell to a 2x2 flat colour:
 * a black Thompson, a green MP40. The block has about 130 KiB idle after the
 * effects are warmed; GC_FX_TOP_RESERVE of it stays for effects. */
static __attribute__((unused)) byte *R_GCAllocFxPixelsTop( size_t bytes )
{
	const size_t need = ( bytes + 31u ) & ~(size_t)31u;
	byte *out;

	if( bytes == 0 || gc_fx_scratch || gc_fx_top_count >= GC_FX_TOP_ALLOCS
		|| gc_fx_pixels_used + gc_fx_top_used + need + GC_FX_TOP_RESERVE > GC_FX_PIXELS_BYTES )
		return NULL;
	gc_fx_top_used += need;
	gc_fx_top_at[gc_fx_top_count++] = (uint)( GC_FX_PIXELS_BYTES - gc_fx_top_used );
	out = gc_fx_pixels + GC_FX_PIXELS_BYTES - gc_fx_top_used;
	memset( out, 0, need );
	return out;
}

static void R_GCFreeFxPixels( const void *ptr )
{
	const uint at = (uint)((const byte *)ptr - gc_fx_pixels );
	int i;

	if( gc_fx_top_used && at >= GC_FX_PIXELS_BYTES - gc_fx_top_used )
	{
		for( i = gc_fx_top_count - 1; i >= 0; i-- )
		{
			if( gc_fx_top_at[i] == at )
			{
				gc_fx_top_at[i] |= 0x80000000u;
				break;
			}
		}
		while( gc_fx_top_count > 0 && ( gc_fx_top_at[gc_fx_top_count - 1] & 0x80000000u ))
			gc_fx_top_count--;
		gc_fx_top_used = gc_fx_top_count > 0
			? GC_FX_PIXELS_BYTES - ( gc_fx_top_at[gc_fx_top_count - 1] & 0x7fffffffu ) : 0;
		return;
	}
	for( i = gc_fx_pixels_count - 1; i >= 0; i-- )
	{
		if( gc_fx_pixels_at[i] == at )
		{
			gc_fx_pixels_at[i] |= 0x80000000u;
			break;
		}
	}
	while( gc_fx_pixels_count > 0 && ( gc_fx_pixels_at[gc_fx_pixels_count - 1] & 0x80000000u ))
		gc_fx_pixels_used = gc_fx_pixels_at[--gc_fx_pixels_count] & 0x7fffffffu;
}

size_t R_GCFxPixelsFree( void )
{
	return GC_FX_PIXELS_BYTES - gc_fx_pixels_used - gc_fx_scratch - gc_fx_top_used;
}

/* The unused end of the block as scratch for one sprite load: the shrunk copy
 * of a large sprite file (cl_game.c) is 50 KiB in one piece, which the
 * fragmented heap of a match cannot give. One loan at a time; frames keep
 * filling the block from the start meanwhile. */
byte *R_GCFxScratchAlloc( size_t bytes )
{
	const size_t need = ( bytes + 31u ) & ~(size_t)31u;

	if( gc_fx_scratch || bytes == 0 || gc_fx_pixels_used + need + gc_fx_top_used > GC_FX_PIXELS_BYTES )
		return NULL;
	gc_fx_scratch = need;
	return gc_fx_pixels + GC_FX_PIXELS_BYTES - gc_fx_top_used - need;
}

void R_GCFxScratchFree( void )
{
	gc_fx_scratch = 0;
}

/* Mip 0 is 32-byte aligned inside a slightly larger block so the GX path can
 * use it as a texture in place (R_GXNativeTexture in r_gx_world.c). */
void *GC_TexRegionAlloc( size_t bytes );
qboolean GC_TexRegionFree( void *p );

static pixel_t *R_GCAllocMip( image_t *tex, uint level, size_t bytes )
{
	byte *fx = R_GCAllocFxPixels( bytes );

	if( fx )
	{
		if( level == 0 )
			tex->gc_pixels_base = fx;
		return (pixel_t *)fx;
	}
	/* Per-map budget: mips live in the persistent texture region at the top
	 * of the map-load arena when it has room (32-byte aligned, zeroed), so
	 * the heap keeps its headroom for entity spawns and level changes. */
	{
		byte *region = (byte *)GC_TexRegionAlloc( bytes );

		if( region )
		{
			if( level == 0 )
				tex->gc_pixels_base = region;
			return (pixel_t *)region;
		}
	}
	byte *base = (byte *)Mem_TryCalloc( r_temppool, bytes + ( level == 0 ? 31 : 0 ));
	if( !base && level == 0 )
	{
		base = R_GCAllocTinyMip( bytes );
		if( base )
		{
			tex->gc_pixels_base = base;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: packed emergency mip %s bytes=%s\n",
				tex->name, Q_memprint( bytes ));
			return (pixel_t *)base;
		}
	}
	if( !base && level == 0 )
	{
		pixel_t *overflow = R_GCAllocStudioSkinOverflow( tex, bytes );
		if( overflow )
			return overflow;
	}

	if( !base || level != 0 )
		return (pixel_t *)base;
	tex->gc_pixels_base = base;
	return (pixel_t *)(((uintptr_t)base + 31 ) & ~(uintptr_t)31 );
}

void R_GCFreeMip( image_t *tex, uint level )
{
	const void *fx = level == 0 && tex->gc_pixels_base ? (void *)tex->gc_pixels_base : (void *)tex->pixels[level];

	if( R_GCIsFxPixels( fx ))
	{
		R_GCFreeFxPixels( fx );
		if( level == 0 )
			tex->gc_pixels_base = NULL;
		return;
	}
	if( GC_TexRegionFree( (void *)fx ))
	{
		if( level == 0 )
			tex->gc_pixels_base = NULL;
		return;
	}
	if( level == 0 && tex->gc_pixels_base )
	{
		if( R_GCFreeTinyMip( tex->gc_pixels_base ))
		{
			tex->gc_pixels_base = NULL;
			return;
		}
		if( R_GCIsStudioSkinOverflow( tex->gc_pixels_base ))
		{
			Mod_GCStudioSkinFree();
			tex->gc_pixels_base = NULL;
			return;
		}
		Mem_Free( tex->gc_pixels_base );
		tex->gc_pixels_base = NULL;
		return;
	}
	Mem_Free( tex->pixels[level] );
}
#endif

#if XASH_GAMECUBE
void Image_GCPurgeDecodeScratch( void );

#endif

#define TEXTURES_HASH_SIZE ( MAX_TEXTURES >> 2 )

static image_t r_images[MAX_TEXTURES];
static image_t *r_imagesHashTable[TEXTURES_HASH_SIZE];
static uint    r_numImages;

#if XASH_GAMECUBE
/* Texture slot accounting (R_GCTextureSlotReport). A slot that is lost, a
 * texture that comes up short of MEM1 or a table that fills is counted and
 * reported, never dropped silently. */
static struct
{
	uint peak;		/* highest r_numImages */
	uint live_peak;		/* most named slots at once */
	uint failed;		/* loads that gave up: slot handed back */
	uint degraded;		/* uploads short of MEM1: fewer mips, no alpha or a 2x2 stand-in */
	uint stub;		/* of those, 2x2 stand-ins */
	uint reclaimed;		/* stale world-pack slots taken back when the table filled */
	uint folded;		/* names too long for a slot, hashed */
	uint warned;		/* near-full warnings printed */
} r_gc_slots;
/* R_GCPackedRelease moves this on: a packed slot stamped with an older one
 * belongs to a world pack that is gone. */
static unsigned short r_gc_pack_gen = 1;
/* The first textures that came up short this map, for the report. */
#define GC_DEGRADED_NAMES 8
static char r_gc_degraded_names[GC_DEGRADED_NAMES][48];
static byte r_gc_degraded_kind[GC_DEGRADED_NAMES];
static int r_gc_degraded_count;
static void R_GCNoteDegraded( image_t *tex, int kind );
static void R_GCNoteFailedLoad( image_t *tex );
#endif

#if XASH_GAMECUBE
#if XASH_GAMECUBE
qboolean Mod_GCIsStudioBssCache( const void *ptr );
byte *Mod_GCStudioBssAlloc( size_t size );
qboolean r_gc_studio_skins_in_arena;
#endif

void R_GCTrimTextureMips( void )
{
	int i, trimmed = 0;
	for( i = 0; i < (int)r_numImages; i++ )
	{
		image_t *image = &r_images[i];
		int level;
		if( !image->pixels[0] ) continue;
		for( level = 1; level < 4; level++ )
		{
			if( image->pixels[level] )
			{
				R_GCFreeMip( image, level );
				image->pixels[level] = NULL;
				trimmed++;
			}
		}
		image->numMips = 1;
	}
	if( trimmed )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: trimmed %d resident texture mips under MEM1 pressure\n", trimmed );
}
#endif

#if XASH_GAMECUBE
static qboolean GC_IsFullRes2DImage( const image_t *tex )
{
	if( !tex || COM_StringEmpty( tex->name ))
		return false;

	if( !Q_strnicmp( tex->name, "gfx/", 4 ))
		return true;
	if( !Q_strnicmp( tex->name, "resource/", 9 ))
		return true;
	if( tex->name[0] == '#' )
		return true;

	return false;
}
#endif

#define IsLightMap( tex ) ( FBitSet(( tex )->flags, TF_ATLAS_PAGE ))
/*
=================
R_GetTexture

acess to array elem
=================
*/
image_t *R_GetTexture( unsigned int texnum )
{
#if XASH_GAMECUBE
	/* Studio/world paths can transiently hand a raw MDL offset or a stomped
	 * index (c4a3 CapFaces after aliased surfedges). Never Host_Error here. */
	if( texnum >= MAX_TEXTURES )
	{
		static int bad_tex_reports;
		if( bad_tex_reports++ < 5 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: R_GetTexture bad texnum=%u (max=%d)\n",
				texnum, MAX_TEXTURES );
		return &r_images[0];
	}
#else
	ASSERT( texnum >= 0 && texnum < MAX_TEXTURES );
#endif
	return &r_images[texnum];
}

/*
=================
GL_Bind
=================
*/
void GAME_EXPORT GL_Bind( int tmu, unsigned int texnum )
{
	image_t *image = &r_images[texnum];

	if( vid.rendermode == kRenderNormal )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetFillSpans8;
	}
	else if( vid.rendermode == kRenderTransAdd )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansAdditive;
	}
	else if( vid.rendermode == kRenderGlow )
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansGlow;
	}
	else if( image->alpha_pixels )
	{
		r_affinetridesc.pskin = image->alpha_pixels;
		d_pdrawspans = R_PolysetDrawSpansTextureBlended;
	}
	else
	{
		r_affinetridesc.pskin = image->pixels[0];
		d_pdrawspans = R_PolysetDrawSpansBlended;
	}

	r_affinetridesc.skinwidth = image->width;
	r_affinetridesc.skinheight = image->height;
#if XASH_GAMECUBE
	/* Studio Flipper mesh path may not have ForceBegin yet — TriAPI-only
	 * bind left r_gx_studio_bound_tex=0 and EmitTriC fell back to white (G376). */
	{
		extern unsigned r_gx_effects_pending_texnum;

		r_gx_effects_pending_texnum = texnum;
	}
	if( R_GXTriApiIsActive() || R_GXStudioIsActive() )
		R_GXStudioBindTexnum( texnum );
#endif
}

/*
==================
GL_CalcTextureSize
==================
*/
static size_t GL_CalcTextureSize( int width, int height, int depth )
{
	// pixel_t is 16-bit (2 bytes). width * height is at most 1024*1024,
	// so this fits in 32-bit. depth is typically 1 for 2D textures.
	return (size_t)width * height * depth * sizeof( pixel_t );
}

/*
================
GL_SetTextureDimensions
================
*/
static void GL_SetTextureDimensions( image_t *tex, int width, int height, int depth )
{
	int maxTextureSize = 1024;
	int maxDepthSize = 1;

	Assert( tex != NULL );

	// store original sizes
	tex->srcWidth = width;
	tex->srcHeight = height;

#if XASH_GAMECUBE
	/* Cinematic texture must stay at framebuffer size; never halve for quality tiers. */
	if( !Q_strcmp( tex->name, "*cintexture" ))
	{
		tex->width = Q_max( 1, width );
		tex->height = Q_max( 1, height );
		tex->depth = Q_max( 1, depth );
		return;
	}

	{
		int q = GC_GetVisualQuality();

		if( q == 0 )
			maxTextureSize = FBitSet( tex->flags, TF_FONT ) ? 256 : 128; /* see GL_UploadTexture */
		else if( q == 1 && !GC_IsFullRes2DImage( tex ))
			maxTextureSize = 256;
		/* Menu/HUD/UI images are frequently drawn fullscreen. Keep their
		 * source resolution at standard quality so
		 * assets like gfx/shell/splash.bmp do not get visibly pixelated. */
		// else quality 2 or UI image: keep maxTextureSize at 1024 (default)
	}
#endif

	if( width > maxTextureSize || height > maxTextureSize || depth > maxDepthSize )
	{
		while( width > maxTextureSize || height > maxTextureSize )
		{
			width >>= 1;
			height >>= 1;
		}
	}

	// set the texture dimensions
	tex->width = Q_max( 1, width );
	tex->height = Q_max( 1, height );
	tex->depth = Q_max( 1, depth );
}

/*
=================
GL_BuildMipMap

Operates in place, quartering the size of the texture
=================
*/
static void GL_BuildMipMap( byte *in, int srcWidth, int srcHeight, int srcDepth, int flags )
{
	byte   *out = in;
	int    instride = ALIGN( srcWidth * 4, 1 );
	vec3_t normal = { 0.0f, 0.0f, 0.0f };

	if( !in )
		return;

#if XASH_GAMECUBE
	if( GC_GetVisualQuality() == 0 && FBitSet( flags, TF_NORMALMAP ))
		return;
#endif

	int mipWidth = Q_max( 1, ( srcWidth >> 1 ));
	int mipHeight = Q_max( 1, ( srcHeight >> 1 ));

	// quality 0 (low-memory): skip mipmap generation for very small textures
	// to reduce CPU pressure and avoid degenerate 1x1 mips
#if XASH_GAMECUBE
	if( GC_GetVisualQuality() == 0 && ( mipWidth <= 1 && mipHeight <= 1 ))
		return;
#endif
	int outpadding = ALIGN( mipWidth * 4, 1 ) - mipWidth * 4;

	if( FBitSet( flags, TF_ALPHACONTRAST ))
	{
		memset( in, mipWidth, mipWidth * mipHeight * 4 );
		return;
	}

	// move through all layers
	for( int z = 0; z < srcDepth; z++ )
	{
		if( FBitSet( flags, TF_NORMALMAP ))
		{
			for( int y = 0; y < mipHeight; y++, in += instride * 2, out += outpadding )
			{
				byte *next = ((( y << 1 ) + 1 ) < srcHeight ) ? ( in + instride ) : in;
				for( int x = 0, row = 0; x < mipWidth; x++, row += 8, out += 4 )
				{
					if((( x << 1 ) + 1 ) < srcWidth )
					{
						normal[0] = MAKE_SIGNED( in[row + 0] ) + MAKE_SIGNED( in[row + 4] )
							    + MAKE_SIGNED( next[row + 0] ) + MAKE_SIGNED( next[row + 4] );
						normal[1] = MAKE_SIGNED( in[row + 1] ) + MAKE_SIGNED( in[row + 5] )
							    + MAKE_SIGNED( next[row + 1] ) + MAKE_SIGNED( next[row + 5] );
						normal[2] = MAKE_SIGNED( in[row + 2] ) + MAKE_SIGNED( in[row + 6] )
							    + MAKE_SIGNED( next[row + 2] ) + MAKE_SIGNED( next[row + 6] );
					}
					else
					{
						normal[0] = MAKE_SIGNED( in[row + 0] ) + MAKE_SIGNED( next[row + 0] );
						normal[1] = MAKE_SIGNED( in[row + 1] ) + MAKE_SIGNED( next[row + 1] );
						normal[2] = MAKE_SIGNED( in[row + 2] ) + MAKE_SIGNED( next[row + 2] );
					}

					if( !VectorNormalizeLength( normal ))
						VectorSet( normal, 0.5f, 0.5f, 1.0f );

					out[0] = 128 + (byte)( 127.0f * normal[0] );
					out[1] = 128 + (byte)( 127.0f * normal[1] );
					out[2] = 128 + (byte)( 127.0f * normal[2] );
					out[3] = 255;
				}
			}
		}
		else
		{
			for( int y = 0; y < mipHeight; y++, in += instride * 2, out += outpadding )
			{
				byte *next = ((( y << 1 ) + 1 ) < srcHeight ) ? ( in + instride ) : in;
				for( int x = 0, row = 0; x < mipWidth; x++, row += 8, out += 4 )
				{
					if((( x << 1 ) + 1 ) < srcWidth )
					{
						out[0] = ( in[row + 0] + in[row + 4] + next[row + 0] + next[row + 4] ) >> 2;
						out[1] = ( in[row + 1] + in[row + 5] + next[row + 1] + next[row + 5] ) >> 2;
						out[2] = ( in[row + 2] + in[row + 6] + next[row + 2] + next[row + 6] ) >> 2;
						out[3] = ( in[row + 3] + in[row + 7] + next[row + 3] + next[row + 7] ) >> 2;
					}
					else
					{
						out[0] = ( in[row + 0] + next[row + 0] ) >> 1;
						out[1] = ( in[row + 1] + next[row + 1] ) >> 1;
						out[2] = ( in[row + 2] + next[row + 2] ) >> 1;
						out[3] = ( in[row + 3] + next[row + 3] ) >> 1;
					}
				}
			}
		}
	}
}

/*
===============
GL_UploadTexture

upload texture into video memory
===============
*/
static qboolean GL_UploadTextureBody( image_t *tex, rgbdata_t *pic );

#if XASH_GAMECUBE && defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
/*
A view model skin's chromakey, applied to the decoded RGBA in place before it
is encoded as CMPR. Same rules as the RGB565 path below (vm_rgb565) and the
ARAM skin builder (R_GXSkinBuildTiled): key colours become holes; the hands
keep them as a 1-bit cut-out, a gun skin floods them from its neighbours so no
key colour is left to bleed under the linear filter. Returns true when the
skin is a cut-out.
*/
static qboolean R_GCViewModelSkinKey( byte *rgba, int w, int h, qboolean hands, qboolean onebit )
{
	const int n = w * h;
	int i, pass, holes = 0;
	byte last[3] = { 96, 80, 64 };	/* warm wood fallback */

	for( i = 0; i < n; i++ )
	{
		byte *p = rgba + i * 4;
		const unsigned r8 = p[0], g8 = p[1], b8 = p[2];
		qboolean key = false;

		if( onebit && p[3] < 128 )
			key = true;
		else if( r8 > 200 && b8 > 180 && g8 + 40 < r8 && g8 + 40 < b8 )
			key = true;	/* magenta / hot pink */
		else if( r8 < 40 && g8 < 40 && b8 > 200 )
			key = true;	/* blue */
		else if( r8 > 220 && g8 < 40 && b8 > 220 )
			key = true;
		else if( hands && r8 < 16 && g8 < 16 && b8 < 16 )
			key = true;	/* the hands atlas keys on black */
		p[3] = key ? 0 : 255;
		if( key )
			holes++;
	}
	if( !holes )
		return false;
	if( hands )
		return true;
	for( pass = 0; pass < 64 && holes; pass++ )
	{
		for( i = 0; i < n; i++ )
		{
			byte *p = rgba + i * 4;
			const int px = i % w, py = i / w;
			int ox, oy;

			if( p[3] )
			{
				if( p[3] == 255 )
					continue;
				p[3] = 255;	/* filled last pass */
				continue;
			}
			for( oy = -1; oy <= 1 && !p[3]; oy++ )
				for( ox = -1; ox <= 1 && !p[3]; ox++ )
				{
					const int sx = px + ox, sy = py + oy;
					const byte *q;

					if( sx < 0 || sy < 0 || sx >= w || sy >= h )
						continue;
					q = rgba + ( sy * w + sx ) * 4;
					if( q[3] != 255 )
						continue;
					p[0] = q[0]; p[1] = q[1]; p[2] = q[2];
					p[3] = 254;	/* a source for the next pass, not this one */
					holes--;
				}
		}
	}
	for( i = 0; i < n; i++ )
	{
		byte *p = rgba + i * 4;

		if( p[3] == 0 )
		{
			p[0] = last[0]; p[1] = last[1]; p[2] = last[2];
		}
		else
		{
			last[0] = p[0]; last[1] = p[1]; last[2] = p[2];
		}
		p[3] = 255;
	}
	return false;
}
#endif

/* GameCube: menu/UI images (resource/, gfx/shell/) may take their pixel and
 * alpha planes from the boot arena when the heap is short before the first
 * map load.  They are released by R_GcFreeMenuImages, which the first map
 * load runs before closing the arena. */
static qboolean GL_UploadTexture( image_t *tex, rgbdata_t *pic )
{
#if XASH_GAMECUBE
	const qboolean menu_image = tex && ( !Q_strnicmp( tex->name, "resource/", 9 )
		|| !Q_strnicmp( tex->name, "gfx/shell/", 10 ));
	qboolean ok;

	if( menu_image )
		GC_BootArenaSetMenuScope( true );
	ok = GL_UploadTextureBody( tex, pic );
	if( menu_image )
		GC_BootArenaSetMenuScope( false );
	return ok;
#else
	return GL_UploadTextureBody( tex, pic );
#endif
}

static qboolean GL_UploadTextureBody( image_t *tex, rgbdata_t *pic )
{
	byte     *data;
	qboolean normalMap = false;

#if XASH_GAMECUBE
	int q = GC_GetVisualQuality();
#else /* !XASH_GAMECUBE */
	int q = 1;
#endif /* XASH_GAMECUBE */

	tex->fogParams[0] = pic->fogParams[0];
	tex->fogParams[1] = pic->fogParams[1];
	tex->fogParams[2] = pic->fogParams[2];
	tex->fogParams[3] = pic->fogParams[3];
	GL_SetTextureDimensions( tex, pic->width, pic->height, pic->depth );

	// gEngfuncs.Con_Printf("%s %d %d\n", tex->name, tex->width, tex->height );

	Assert( pic != NULL );
	Assert( tex != NULL );

	if( !pic->buffer )
		return true;

	byte *buf = pic->buffer;

	int mipCount = 4;

	// NOTE: only single uncompressed textures can be resamples, no mips, no layers, no sides
	// In low-memory mode, clamp resampling target to 128x128 to reduce CPU/memory pressure
#if XASH_GAMECUBE
	int resampleWidth = tex->width;
	int resampleHeight = tex->height;
	qboolean clamp_ui = false;

	/* Menu/UI textures (TF_NOMIPMAP|TF_CLAMP) are large TGA tiles. Cap ordinary
	 * chrome at 128, but keep the dedicated gc_menu background/logo at native
	 * GameCube resolution for the main menu. */
	if( FBitSet( tex->flags, TF_NOMIPMAP ) && FBitSet( tex->flags, TF_CLAMP ))
		clamp_ui = true;

	/* Fonts keep their atlas width: CL_DrawCharacter addresses glyphs in the
	 * source layout, and the 256-wide credits font resampled to 128 drew
	 * sheared, interleaved glyphs (32 KiB at 256x64 is affordable). */
	if(( q == 0 || clamp_ui ) && !FBitSet( tex->flags, TF_FONT ))
	{
		int ui_cap = 128;
		if( tex->name[0] && Q_stristr( tex->name, "gc_menu/background" ))
			ui_cap = 320;
		else if( tex->name[0] && Q_stristr( tex->name, "gc_menu/bg_" ))
			ui_cap = 160;
		else if( tex->name[0] && Q_stristr( tex->name, "gc_menu/logo" ))
			ui_cap = 512;
		resampleWidth = Q_min( resampleWidth, ui_cap );
		resampleHeight = Q_min( resampleHeight, ui_cap );
		tex->width = resampleWidth;
		tex->height = resampleHeight;
	}
	/* Viewmodel skins decode at 96² (Image_GCMaxLoadDimension); keep that
	 * and skip the NPC overflow stepper that would crush them to 48. */
	{
		const qboolean vm_skin = ( tex->name[0] == '#'
			&& Q_stristr( tex->name, "models/v_" ) != NULL );

		if( vm_skin )
		{
			/* Keep MDL's power-of-two decode (128²) when the skin cannot be
			 * streamed. With the ARAM skin stream the resident low mip is
			 * only 64² (8 KiB): the source-resolution skin is attached to
			 * ARAM by R_StudioLoadTexture, so seven Garand skins cost
			 * ~56 KiB in the shared studio region and cannot OOM to 2x2. */
			const int vm_cap = R_GXSkinLowCap();

			resampleWidth = (int)pic->width;
			resampleHeight = (int)pic->height;
			while( resampleWidth > vm_cap || resampleHeight > vm_cap )
			{
				resampleWidth = Q_max( 1, resampleWidth >> 1 );
				resampleHeight = Q_max( 1, resampleHeight >> 1 );
			}
			tex->width = resampleWidth;
			tex->height = resampleHeight;
			{
				static qboolean vm_dim_logged;
				if( !vm_dim_logged )
				{
					vm_dim_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: VM upload dim %s pic=%dx%d -> %dx%d\n",
						tex->name, pic->width, pic->height, resampleWidth, resampleHeight );
				}
			}
		}
		/* Native studio skins have no soft-renderer consumer after upload.  Keep
		 * every retail texture entry, but bound decoded residency so the complete
		 * tram cast fits beside the compact MDLs in the fixed studio arena.
		 * Prefer 96²; when the overflow bump cannot hold this plane, step down
		 * so later scientist/barney skins stay off defaultTexture (G381). */
		else if( r_gc_studio_skins_in_arena && !FBitSet( tex->flags, TF_FONT ))
		{
			int cap = 96;
			size_t rem = Mod_GCStudioSkinRemaining();

			while( cap >= 48 )
			{
				uint cw = (uint)Q_min( resampleWidth, cap );
				uint ch = (uint)Q_min( resampleHeight, cap );
				size_t need = (size_t)cw * (size_t)ch * sizeof( pixel_t ) + 31u;

				if( rem == 0 || need <= rem )
					break;
				cap -= 16;
			}
			resampleWidth = Q_min( resampleWidth, cap );
			resampleHeight = Q_min( resampleHeight, cap );
			tex->width = resampleWidth;
			tex->height = resampleHeight;
		}
	}
#endif

#if XASH_GAMECUBE
	/* Effect sprite frames (explosions, smoke, blood, flashes) as GX CMPR: a
	 * quarter of the RGB565 residency, which pays for frames at twice the
	 * size in the effect block above (cl_sprite.c caps them at 64 px, was 32).
	 * At 32x16 DoD's explosion burst was a shapeless haze. Only frames without
	 * real alpha: opaque (additive sprites) or cut-out (alphatest). */
	if( gc_sprite_effect_load && tex->name[0] == '#' && Q_stristr( tex->name, "sprites/" )
		&& pic->type == PF_RGBA_32 && pic->width >= 8 && pic->height >= 8 && pic->depth <= 1
		&& !gEngfuncs.Sys_CheckParm( "-gcnocmprsprites" ))
	{
		const int n = pic->width * pic->height;
		qboolean masked = false, soft = false;
		int i;

		for( i = 0; i < n; i++ )
		{
			const byte a = buf[i * 4 + 3];

			if( a == 0 )
				masked = true;
			else if( a != 255 )
			{
				soft = true;
				break;
			}
		}
		if( !soft )
		{
			int cw, ch;
			size_t bytes;
			byte *dst;

			R_GXCmprSkinSize( pic->width, pic->height, &cw, &ch );
			bytes = R_GXCmprBytes( cw, ch );
			dst = (byte *)R_GCAllocMip( tex, 0, bytes );
			if( dst )
			{
				static int fx_cmpr_logged;

				tex->width = cw;
				tex->height = ch;
				tex->depth = 1;
				tex->alpha_pixels = NULL;
				ClearBits( tex->flags, TF_HAS_ALPHA );
				tex->gc_gx_native_alpha = R_GXEncodeCmprSkin( buf, pic->width, pic->height, cw, ch, masked, dst ) ? 1 : 0;
				tex->pixels[0] = (pixel_t *)dst;
				tex->gc_gx_native = true;
				tex->gc_gx_cmpr = 1;
				tex->numMips = 1;
				tex->size = bytes;
				if( fx_cmpr_logged++ < 6 )
					gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR effect sprite %s %dx%d -> %dx%d masked=%d (%s)\n",
						tex->name, pic->width, pic->height, cw, ch, masked ? 1 : 0, Q_memprint( bytes ));
				return true;
			}
		}
	}
#endif

#if XASH_GAMECUBE && defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* DoD view model skins as GX CMPR. The 192 KiB window that streams the
	 * full skin from ARAM never fits beside a DoD match (about 100 KiB of
	 * heap is free), so the gun drew from its 64 px RGB565 low mip. CMPR is
	 * a quarter of the bytes per texel: the same 8 KiB holds the skin at
	 * 128 px, twice the detail each way, resident. */
	if( tex->name[0] == '#' && Q_stristr( tex->name, "models/v_" )
		&& pic->type == PF_RGBA_32 && pic->width >= 8 && pic->height >= 8 && pic->depth <= 1
		&& !gEngfuncs.Sys_CheckParm( "-gcnocmprvmskins" ))
	{
		int cw, ch;
		size_t bytes;
		byte *dst = NULL;

		R_GXCmprSkinSize( pic->width, pic->height, &cw, &ch );
		const int vm_cmpr_cap = gEngfuncs.Sys_CheckParm( "-gcvm128" ) ? 128 : 256;

		while(( cw > vm_cmpr_cap || ch > vm_cmpr_cap ) && cw > 8 && ch > 8 )
		{
			cw >>= 1;
			ch >>= 1;
		}
		bytes = R_GXCmprBytes( cw, ch );
		if( r_gc_studio_skins_in_arena )
			dst = (byte *)R_GCAllocStudioSkinOverflow( tex, bytes );
		if( !dst && ( dst = R_GCAllocFxPixelsTop( bytes )) != NULL )
			tex->gc_pixels_base = dst;
		if( !dst )
			dst = (byte *)R_GCAllocMip( tex, 0, bytes );
		if( dst && !((uintptr_t)dst & 31 ))
		{
			static int vm_cmpr_logged;
			const qboolean hands = Q_stristr( tex->name, "hands" ) != NULL;
			const qboolean onebit = !sw_noalphabrushes.value && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA );
			const qboolean masked = R_GCViewModelSkinKey( buf, pic->width, pic->height, hands, onebit );

			tex->width = cw;
			tex->height = ch;
			tex->depth = 1;
			tex->alpha_pixels = NULL;
			ClearBits( tex->flags, TF_HAS_ALPHA );
			tex->gc_gx_native_alpha = R_GXEncodeCmprSkin( buf, pic->width, pic->height, cw, ch, masked, dst ) ? 1 : 0;
			tex->pixels[0] = (pixel_t *)dst;
			tex->gc_gx_native = true;
			tex->gc_gx_cmpr = 1;
			tex->numMips = 1;
			tex->size = bytes;
			if( vm_cmpr_logged++ < 12 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR view model skin %s %dx%d -> %dx%d masked=%d (%s)\n",
					tex->name, pic->width, pic->height, cw, ch, masked ? 1 : 0, Q_memprint( bytes ));
			return true;
		}
		{
			static int vm_cmpr_fail_logged;

			if( vm_cmpr_fail_logged++ < 4 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR view model skin %s no room (%s, window left %s, effect block %s)\n",
					tex->name, Q_memprint( bytes ), Q_memprint( Mod_GCStudioSkinRemaining( )),
					Q_memprint( R_GCFxPixelsFree( )));
		}
	}
#endif

#if XASH_GAMECUBE
	/* (Studio skins carry TF_FONT on GameCube to skip resampling, so it is
	 * not a test here: the "#models/" name already excludes fonts.)
	 * Character skins as GX CMPR: a quarter of the RGB565 residency, so a
	 * map's whole cast keeps retail-resolution skins (r_gx_cmpr.c).  Encoded
	 * straight from the decoded source, resampled on the fly to the nearest
	 * power of two (GX REPEAT), into the studio skin window.  Viewmodels keep
	 * their own path (chromakey flood, ARAM full-res stream). */
	if( r_gc_studio_skins_in_arena && tex->name[0] == '#'
		&& Q_stristr( tex->name, "models/" ) && !Q_stristr( tex->name, "models/v_" )
		&& pic->width >= 8 && pic->height >= 8
		&& pic->depth <= 1 && !gEngfuncs.Sys_CheckParm( "-gcnocmprskins" ))
	{
		int cw, ch;
		byte *dst;
		size_t bytes;

		R_GXCmprSkinSize( pic->width, pic->height, &cw, &ch );
		bytes = R_GXCmprBytes( cw, ch );
		dst = (byte *)R_GCAllocStudioSkinOverflow( tex, bytes );
		if( !dst )
			dst = (byte *)R_GCAllocMip( tex, 0, bytes );
		/* GX samples CMPR only from 32-aligned texels (R_GXNativeTexture): an unaligned plane would draw
		 * as 16-bit texels, garbage. Take the plain path instead. */
		if( dst && ((uintptr_t)dst & 31 ))
		{
			static int cmpr_align_logs;

			if( cmpr_align_logs++ < 4 )
				gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: CMPR skin %s at %p is not 32-byte aligned, not CMPR\n",
					tex->name, (void *)dst );
			dst = NULL;
		}
		if( dst )
		{
			const qboolean masked = !sw_noalphabrushes.value && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA );

			tex->width = cw;
			tex->height = ch;
			tex->depth = 1;
			tex->alpha_pixels = NULL;
			ClearBits( tex->flags, TF_HAS_ALPHA );
			tex->gc_gx_native_alpha = R_GXEncodeCmprSkin( buf, pic->width, pic->height, cw, ch, masked, dst ) ? 1 : 0;
			tex->pixels[0] = (pixel_t *)dst;
			tex->gc_gx_native = true;
			tex->gc_gx_cmpr = 1;
			tex->numMips = 1;
			tex->size = bytes;
			{
				static int cmpr_logged;

				if( cmpr_logged++ < 4 || Q_stristr( tex->name, "models/player" ))
					gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR skin %s %dx%d -> %dx%d (%s)\n",
						tex->name, pic->width, pic->height, cw, ch, Q_memprint( bytes ));
			}
			return true;
		}
		{
			static int cmpr_fail_logs;

			if( cmpr_fail_logs++ < 4 || Q_stristr( tex->name, "models/player" ))
				gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR skin %s no room (%s, window left %s)\n",
					tex->name, Q_memprint( bytes ), Q_memprint( Mod_GCStudioSkinRemaining( )));
		}
	}
	else if( tex->name[0] == '#' && Q_stristr( tex->name, "models/" ))
	{
		static int cmpr_skip_logs;

		if( cmpr_skip_logs++ < 4 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR skin skip %s arena=%d font=%d %dx%d depth=%d\n",
				tex->name, r_gc_studio_skins_in_arena ? 1 : 0, FBitSet( tex->flags, TF_FONT ) ? 1 : 0,
				pic->width, pic->height, pic->depth );
	}
	tex->gc_gx_cmpr = 0;
#endif

	if((( pic->width != tex->width ) || ( pic->height != tex->height )))
	{
#if XASH_GAMECUBE
		if( q == 0 || clamp_ui )
			data = GL_ResampleTexture( buf, pic->width, pic->height, resampleWidth, resampleHeight, normalMap );
		else
#endif
			data = GL_ResampleTexture( buf, pic->width, pic->height, tex->width, tex->height, normalMap );
	}
	else
		data = buf;

#if XASH_GAMECUBE
	if( !data )
	{
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: no MEM1 to resample %s %dx%d, upload skipped\n",
			tex->name, pic->width, pic->height );
		return false;
	}
#endif

	// mips will be auto-generated if desired
	// Low-memory/quality 0 path skips mips to save texture memory pressure
	uint activeMips = mipCount;
	if( q == 0 || FBitSet( tex->flags, TF_NOMIPMAP ))
		activeMips = 1;

	for( uint j = 0; j < activeMips; j++ )
	{
		uint   width = Q_max( 1, ( tex->width >> j ));
		uint   height = Q_max( 1, ( tex->height >> j ));
		size_t texsize = GL_CalcTextureSize( width, height, tex->depth );

		// increase size to workaround triangle renderer bugs
		// it seems to assume memory readable. maybe it was pointed to WAD?
#if XASH_GAMECUBE
		tex->pixels[j] = NULL;
		if( j == 0 )
		{
			tex->gc_pixels_base = NULL;
			tex->gc_gx_native = false;
		}
		/* Studio skins stay in the overflow/heap window — never gc_studio_bss.
		 * Mesh TrimLast rewinds that bump after soft-skin upload; BSS-resident
		 * skin pixels were then overwritten and texnums reused (c4a3 nihilanth
		 * bound *gc_sky_proc as back.bmp, probe 20261105-083835). */
		if( r_gc_studio_skins_in_arena && j == 0 )
			tex->pixels[j] = R_GCAllocStudioSkinOverflow( tex, width * height * sizeof( pixel_t ));
		if( !tex->pixels[j] )
			tex->pixels[j] = R_GCAllocMip( tex, j, width * height * sizeof( pixel_t ));
		/* Decode scratch is transient and may be the last reclaimable MEM1
		 * block when late studio/WAD textures arrive.  Purge it before
		 * declaring a real texture allocation failure; this preserves the
		 * retail texture instead of silently substituting a fallback. */
		if( !tex->pixels[j] )
		{
			Image_GCPurgeDecodeScratch();
			R_GCTrimTextureMips();
			tex->pixels[j] = R_GCAllocMip( tex, j, width * height * sizeof( pixel_t ));
		}
#else
		tex->pixels[j] = (pixel_t *)Mem_Calloc( r_temppool, width * height * sizeof( pixel_t ));
#endif

		// guard against OOM in low-memory mode
		if( !tex->pixels[j] )
		{
			gEngfuncs.Con_Reportf( S_ERROR "%s: OOM allocating %ux%ux%u pixels for %s, truncating mips at %u\n",
				__func__, width, height, tex->depth, tex->name, j );
			if( tex->alpha_pixels )
			{
				Mem_Free( tex->alpha_pixels );
				tex->alpha_pixels = NULL;
			}
#if XASH_GAMECUBE
			/* Skip or partially keep the texture so map load can finish. */
			tex->numMips = j;
			if( tex->numMips == 0 )
			{
				/* Preserve a renderable identity under severe MEM1 pressure:
				 * collapse the texture to a 2x2 resident fallback instead of
				 * dropping it entirely.  The source's first texel is replicated;
				 * higher-quality promotion remains a later streaming opportunity. */
				tex->width = width = 2;
				tex->height = height = 2;
				activeMips = 1;
				tex->pixels[0] = (pixel_t *)Mem_TryCalloc( r_temppool, 4 * sizeof( pixel_t ));
				if( !tex->pixels[0] )
				{
					gEngfuncs.Con_Reportf( S_WARN "%s: skipping texture %s (fallback mip OOM)\n", __func__, tex->name );
					return false;
				}
				for( uint fallback = 0; fallback < 4; fallback++ )
					tex->pixels[0][fallback] = (pixel_t)( buf[0] << 8 | buf[1] );
				gEngfuncs.Con_Reportf( S_WARN "%s: %s using 2x2 fallback mip\n", __func__, tex->name );
				R_GCNoteDegraded( tex, 2 );
			}
			if( tex->numMips )
			{
				gEngfuncs.Con_Reportf( S_WARN "%s: %s using %u mips after OOM\n", __func__, tex->name, tex->numMips );
				R_GCNoteDegraded( tex, 1 );
			}
			if( tex->numMips == 0 )
			{
				tex->numMips = 1;
				tex->size = 4 * sizeof( pixel_t );
			}
			return true;
#else
			return false;
#endif
		}

		// quality 0 (low-memory): never allocate alpha_pixels to reduce pressure
		// also reduce mip count to 1 for all textures in quality 0 to save memory
		if( j == 0 && q == 0 )
		{
			tex->alpha_pixels = NULL;
			// explicitly clear alpha flag in low-memory path to avoid fallback reads
			ClearBits( tex->flags, TF_HAS_ALPHA );
		}
		else if( j == 0 && tex->flags & TF_HAS_ALPHA && q > 0 )
		{
#if XASH_GAMECUBE
			/* GX studio skins are uploaded as RGB565 by R_GXNativeTexture;
			 * retaining a second 16-bit alpha plane only duplicates the same
			 * MEM1 pressure and is not consumed by that native path. */
			if( r_gc_studio_skins_in_arena )
			{
				tex->alpha_pixels = NULL;
				ClearBits( tex->flags, TF_HAS_ALPHA );
			}
			else
				tex->alpha_pixels = (pixel_t *)Mem_TryCalloc( r_temppool, width * height * sizeof( pixel_t ));
			if( !tex->alpha_pixels )
			{
				Image_GCPurgeDecodeScratch();
				tex->alpha_pixels = (pixel_t *)Mem_TryCalloc( r_temppool, width * height * sizeof( pixel_t ));
			}
#else
			tex->alpha_pixels = (pixel_t *)Mem_Calloc( r_temppool, width * height * sizeof( pixel_t ));
#endif
			if( !tex->alpha_pixels )
			{
				gEngfuncs.Con_Reportf( S_WARN "%s: OOM alpha_pixels %ux%ux%u, disabling alpha\n", __func__, width, height, tex->depth );
				ClearBits( tex->flags, TF_HAS_ALPHA );
#if XASH_GAMECUBE
				R_GCNoteDegraded( tex, 1 );
#endif
			}
		}

		if( j == 0 && !( tex->flags & TF_HAS_ALPHA ))
			tex->alpha_pixels = NULL;

		{
			qboolean doAlpha = ( j == 0 && tex->alpha_pixels );
			/* The particle dot (ref_common.c: an 8x8 with alpha 0 round a 4x4 dot) is one-bit too: as
			 * plain colour it went to GX as RGB565 and every particle drew as a full square. */
			qboolean doOneBitAlpha = ( j == 0 && (( !sw_noalphabrushes.value && FBitSet( pic->flags, IMAGE_ONEBIT_ALPHA ))
				|| !Q_strcmp( tex->name, REF_PARTICLE_TEXTURE )));
			/* Viewmodel skins never soft-render; Soft major|minor → SoftToRGB565
			 * freckles wood/cloth (ava-play99-31). Store linear RGB565 so
			 * R_GXNativeTexture can swizzle without a second decode. */
			const qboolean vm_rgb565 = ( tex->name[0] == '#'
				&& Q_stristr( tex->name, "models/v_" ) != NULL );

			for( uint i = 0; i < height * width; i++ )
			{
				unsigned int r, g, b, major, minor;
				const unsigned int a8 = data[i * 4 + 3];
				// seems to look better
				r = data[i * 4 + 0] * BIT( 5 ) / 256;
				g = data[i * 4 + 1] * BIT( 6 ) / 256;
				b = data[i * 4 + 2] * BIT( 5 ) / 256;

				if( vm_rgb565 )
					tex->pixels[j][i] = (pixel_t)(( r << 11 ) | ( g << 5 ) | b );
				else
				{
					// 565 to 332
					major = ((( r >> 2 ) & MASK( 3 )) << 5 ) | (((( g >> 3 ) & MASK( 3 )) << 2 )) | ((( b >> 3 ) & MASK( 2 )));

					// save minor GBRGBRGB
					minor = MOVE_BIT( r, 1, 5 ) | MOVE_BIT( r, 0, 2 ) | MOVE_BIT( g, 2, 7 ) | MOVE_BIT( g, 1, 4 ) | MOVE_BIT( g, 0, 1 ) | MOVE_BIT( b, 2, 6 ) | MOVE_BIT( b, 1, 3 ) | MOVE_BIT( b, 0, 0 );

					tex->pixels[j][i] = major << 8 | ( minor & 0xFF );
				}
				if( doAlpha )
				{
					unsigned int alpha = ( a8 * 8 / 256 ) << ( 16 - 3 );
					tex->alpha_pixels[i] = ( tex->pixels[j][i] >> 3 ) | alpha;
				}
				if( doOneBitAlpha && a8 < 128 )
					tex->pixels[j][i] = TRANSPARENT_COLOR;         // 0000 0011 0100 1001;
				/* VM chromakey punch even when STUDIO_NF_MASKED is clear —
				 * lean hands.bmp pins flags=0x0 (ava-play99-93). Keep this
				 * strict: ava-play99-94 salmon thresholds ate flesh
				 * (center→0x0349) and crashed DecalShoot after flood. */
				if( vm_rgb565 )
				{
					const unsigned r8 = data[i * 4 + 0];
					const unsigned g8 = data[i * 4 + 1];
					const unsigned b8 = data[i * 4 + 2];
					const qboolean hands = ( Q_stristr( tex->name, "hands" ) != NULL );

					/* Magenta / hot pink chromakey leftovers only. */
					if( r8 > 200 && b8 > 180 && g8 + 40 < r8 && g8 + 40 < b8 )
						tex->pixels[j][i] = TRANSPARENT_COLOR;
					else if( r8 < 40 && g8 < 40 && b8 > 200 )
						tex->pixels[j][i] = TRANSPARENT_COLOR;
					else if( r8 > 220 && g8 < 40 && b8 > 220 )
						tex->pixels[j][i] = TRANSPARENT_COLOR;
					/* Lean hands atlas uses palette index 0 (black) as
					 * chromakey — not index 255 (ava-play99-98 n255=0).
					 * Slightly wider than <8 to catch fringe texels that
					 * stayed opaque dark (ava-129 hands halo). Keep below
					 * flesh pinks (ava-play99-94 salmon ate center). */
					else if( hands && r8 < 14 && g8 < 14 && b8 < 14
						&& ( r8 + g8 + b8 ) < 28 )
						tex->pixels[j][i] = TRANSPARENT_COLOR;
				}

			}
			/* No edge-expand punch: ava-play99-99 ate hand flesh into
			 * TRANSPARENT (center=0x0349) once black chromakey holes existed. */
		}

		if( activeMips > 1 && j < ( activeMips - 1 ) )
			GL_BuildMipMap( data, width, height, tex->depth, tex->flags );

		tex->size += texsize;
		tex->numMips++;
	}

		return true;
	}

/*
===============
GL_ProcessImage

do specified actions on pixels
===============
*/
static qboolean GL_ProcessImage( image_t *tex, rgbdata_t *pic )
{
	uint img_flags = 0;

	// force upload texture as RGB or RGBA (detail textures requires this)
	if( tex->flags & TF_FORCE_COLOR )
		pic->flags |= IMAGE_HAS_COLOR;
	if( pic->flags & IMAGE_HAS_ALPHA )
		tex->flags |= TF_HAS_ALPHA;

	if( ImageCompressed( pic->type ))
	{
		if( !pic->numMips )
			tex->flags |= TF_NOMIPMAP; // disable mipmapping by user request

		// clear all the unsupported flags
		tex->flags &= ~TF_KEEP_SOURCE;

		// quality 0 (low-memory): skip expensive uncompression path by marking
		// compressed textures as NOMIPMAP and forcing minimal flags to reduce
		// downstream CPU and memory pressure
#if XASH_GAMECUBE
		if( GC_GetVisualQuality() == 0 )
		{
			ClearBits( tex->flags, TF_HAS_ALPHA );
			ClearBits( tex->flags, TF_FORCE_COLOR );
		}
#endif
	}
	else
	{
		// low-memory path: strip alpha early to prevent downstream buffer allocation
#if XASH_GAMECUBE
		if( GC_GetVisualQuality() == 0 )
		{
			ClearBits( tex->flags, TF_HAS_ALPHA );
			ClearBits( pic->flags, IMAGE_HAS_ALPHA );
		}
#endif

		// copy flag about luma pixels
		if( pic->flags & IMAGE_HAS_LUMA )
			tex->flags |= TF_HAS_LUMA;

		if( pic->flags & IMAGE_QUAKEPAL )
			tex->flags |= TF_QUAKEPAL;

		// create luma texture from quake texture
		if( tex->flags & TF_MAKELUMA )
		{
#if XASH_GAMECUBE
			// quality 0 (low-memory): skip luma generation to reduce texture pressure
			if( GC_GetVisualQuality() > 0 )
#endif
			{
				img_flags |= IMAGE_MAKE_LUMA;
			}
			tex->flags &= ~TF_MAKELUMA;
		}

		if( !FBitSet( tex->flags, TF_IMG_UPLOADED ) && FBitSet( tex->flags, TF_KEEP_SOURCE ))
		{
#if XASH_GAMECUBE
			if( GC_GetVisualQuality() != 0 )
#endif
				tex->original = gEngfuncs.FS_CopyImage( pic ); // because current pic will be expanded to rgba
		}

		/* Soft pack in GL_UploadTexture always samples RGBA (data[i*4+…]).
		 * Indexed and packed RGB24/BGR24 (retail gc_menu bg_/btn_ TGAs) must
		 * expand first — otherwise soft majors mis-align into horizontal
		 * chroma noise on every HUD tile. */
		if( pic->type == PF_INDEXED_24 || pic->type == PF_INDEXED_32
			|| pic->type == PF_RGB_24 || pic->type == PF_BGR_24 )
			img_flags |= IMAGE_FORCE_RGBA;

		/* Match ref_gl: apply MAKE_LUMA / FORCE_RGBA before upload.
		 * A soft-failed RGBA expansion (low MEM1) must not reach the upload:
		 * the soft packer reads the buffer as RGBA. */
		if( pic->buffer && img_flags && !gEngfuncs.Image_Process( &pic, 0, 0, img_flags, 0.0f )
			&& FBitSet( img_flags, IMAGE_FORCE_RGBA ) && pic->type != PF_RGBA_32 )
			return false;

		if( FBitSet( tex->flags, TF_LUMINANCE ))
			ClearBits( pic->flags, IMAGE_HAS_COLOR );
	}
	return true;
}

/*
================
GL_CheckTexName
================
*/
static qboolean GL_CheckTexName( const char *name )
{
	if( COM_StringEmptyOrNULL( name ))
		return false;

	int len = Q_strlen( name );

	// because multi-layered textures can exceed name string
	if( len >= sizeof( r_images->name ))
	{
#if XASH_GAMECUBE
		return true; /* GL_GCFoldTexName hashes it into a slot-sized name */
#else
		gEngfuncs.Con_Printf( S_ERROR "%s: too long name %s (%d)\n", __func__, name, len );
		return false;
#endif
	}

	return true;
}

#if XASH_GAMECUBE
/* A name longer than a slot holds keeps its head and gets the hash of the
 * whole name, so two long names that share a head stay two textures. */
static const char *GL_GCFoldTexName( const char *name, char *out, size_t outsize )
{
	const size_t len = name ? Q_strlen( name ) : 0;
	uint h1 = 2166136261u, h2 = 5381;
	size_t i, keep;

	if( len < sizeof( r_images->name ) || outsize < 24 )
		return name;
	for( i = 0; i < len; i++ )
	{
		h1 = ( h1 ^ (byte)name[i] ) * 16777619u;
		h2 = h2 * 33 + (byte)name[i];
	}
	keep = Q_min( outsize, sizeof( r_images->name )) - 19;
	memcpy( out, name, keep );
	Q_snprintf( out + keep, outsize - keep, "~%08x%08x", h1, h2 );
	if( r_gc_slots.folded++ < 4 )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: texture name %d chars folded to %s\n", (int)len, out );
	return out;
}
#define GC_FOLD_TEXNAME( name ) char gc_fold_buf[sizeof( r_images->name )]; name = GL_GCFoldTexName( name, gc_fold_buf, sizeof( gc_fold_buf ))
#else
#define GC_FOLD_TEXNAME( name )
#endif

#if XASH_GAMECUBE
void R_GCTextureSlotReport( const char *why );
static int R_GCReclaimStaleSlots( void );
#endif

/*
================
GL_TextureForName
================
*/
static image_t *GL_TextureForName( const char *name )
{
	// find the texture in array
	uint hash = COM_HashKey( name, TEXTURES_HASH_SIZE );

	for( image_t *tex = r_imagesHashTable[hash]; tex != NULL; tex = tex->nextHash )
	{
		if( !Q_stricmp( tex->name, name ))
			return tex;
	}

	return NULL;
}

/*
================
GL_AllocTexture
================
*/
static image_t *GL_AllocTexture( const char *name, texFlags_t flags )
{
	image_t *tex;
	uint    i;

	// find a free texture_t slot
	for( i = 0, tex = r_images; i < r_numImages; i++, tex++ )
		if( !tex->name[0] )
			break;

	if( i == r_numImages )
	{
#if XASH_GAMECUBE
		if( r_numImages == MAX_TEXTURES && R_GCReclaimStaleSlots( ) > 0 )
		{
			for( i = 0, tex = r_images; i < r_numImages; i++, tex++ )
				if( !tex->name[0] )
					break;
		}
	}
	if( i == r_numImages )
	{
		if( r_numImages == MAX_TEXTURES )
		{
			R_GCTextureSlotReport( "table full" );
			gEngfuncs.Host_Error( "%s: MAX_TEXTURES limit exceeds (%d slots, loading %s)\n", __func__, MAX_TEXTURES, name );
		}
#else
		if( r_numImages == MAX_TEXTURES )
			gEngfuncs.Host_Error( "%s: MAX_TEXTURES limit exceeds\n", __func__ );
#endif
		r_numImages++;
	}

	tex = &r_images[i];
#if XASH_GAMECUBE
	if( r_numImages > r_gc_slots.peak )
	{
		r_gc_slots.peak = r_numImages;
		/* Say so once at 7/8 full and again at 15/16, while there is still room. */
		if(( r_gc_slots.peak == MAX_TEXTURES - MAX_TEXTURES / 8 && r_gc_slots.warned == 0 )
			|| ( r_gc_slots.peak == MAX_TEXTURES - MAX_TEXTURES / 16 && r_gc_slots.warned == 1 ))
		{
			r_gc_slots.warned++;
			R_GCTextureSlotReport( "nearly full" );
		}
	}
#endif

	// copy initial params
	Q_strncpy( tex->name, name, sizeof( tex->name ));

	// tex->texnum = i; // texnum is used for fast acess into gl_textures array too
	tex->flags = flags;

	// add to hash table
	tex->hashValue = COM_HashKey( name, TEXTURES_HASH_SIZE );
	tex->nextHash = r_imagesHashTable[tex->hashValue];
	r_imagesHashTable[tex->hashValue] = tex;

	return tex;
}

/*
================
GL_DeleteTexture
================
*/
static void GL_DeleteTexture( image_t *tex )
{
	ASSERT( tex != NULL );

#if XASH_GAMECUBE
	/* A slot with a name and no pixels is a load that failed (OOM, decode,
	 * resample): it used to stay named and hashed, so the slot never came
	 * back and every later load of that name found the empty slot and drew
	 * nothing, even once MEM1 had room. Only free slots and world-pack
	 * textures (no soft pixels by design, kept by name for the next map)
	 * are left alone here. */
	if( !tex->name[0] )
		return;
	if( !tex->pixels[0] && ( tex->gc_packed || tex->gc_packed_aram ))
		return;
#else
	// already freed?
	if( !tex->pixels[0] )
		return;

	// debug
	if( !tex->name[0] )
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: trying to free unnamed texture\n", __func__ );
		return;
	}
#endif

	// remove from hash table
	image_t **prev = &r_imagesHashTable[tex->hashValue];

	while( 1 )
	{
		image_t *cur = *prev;
		if( !cur )
			break;

		if( cur == tex )
		{
			*prev = cur->nextHash;
			break;
		}
		prev = &cur->nextHash;
	}

#if XASH_GAMECUBE
	R_GXSkinRelease( tex );
#endif
	// release source
	if( tex->original )
		gEngfuncs.FS_FreeImage( tex->original );

	for( int i = 0; i < 4; i++ )
	{
		if( tex->pixels[i] )
		{
#if XASH_GAMECUBE
			if( !R_GCIsStaticCinematicPixels( tex->pixels[i] )
				&& !Mod_GCIsStudioBssCache( tex->pixels[i] ))
#endif
				R_GCFreeMip( tex, i );
		}
	}
	if( tex->alpha_pixels
#if XASH_GAMECUBE
		&& !Mod_GCIsStudioBssCache( tex->alpha_pixels )
#endif
	)
		Mem_Free( tex->alpha_pixels );

	memset( tex, 0, sizeof( *tex ));
}


#if XASH_GAMECUBE
/* Take a slot out of its hash bucket (it may already be out). */
static void GL_GCUnlinkSlot( image_t *tex )
{
	image_t **prev = &r_imagesHashTable[tex->hashValue % TEXTURES_HASH_SIZE];

	while( *prev && *prev != tex )
		prev = &( *prev )->nextHash;
	if( *prev )
		*prev = tex->nextHash;
	tex->nextHash = NULL;
}

static void R_GCNoteDegraded( image_t *tex, int kind )
{
	int i;

	if( !tex )
		return;
	if( tex->gc_degraded < kind )
	{
		if( !tex->gc_degraded )
			r_gc_slots.degraded++;
		if( kind == 2 )
			r_gc_slots.stub++;
		tex->gc_degraded = (byte)kind;
	}
	for( i = 0; i < r_gc_degraded_count; i++ )
	{
		if( !Q_strnicmp( r_gc_degraded_names[i], tex->name, sizeof( r_gc_degraded_names[i] ) - 1 ))
		{
			if( kind > r_gc_degraded_kind[i] )
				r_gc_degraded_kind[i] = (byte)kind;
			return;
		}
	}
	if( r_gc_degraded_count < GC_DEGRADED_NAMES )
	{
		Q_strncpy( r_gc_degraded_names[r_gc_degraded_count], tex->name, sizeof( r_gc_degraded_names[0] ));
		r_gc_degraded_kind[r_gc_degraded_count++] = (byte)kind;
	}
}

static void R_GCNoteFailedLoad( image_t *tex )
{
	static int failed_logs;

	r_gc_slots.failed++;
	if( tex && failed_logs++ < 8 )
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: texture %s did not load (MEM1 heap %s): slot %d handed back, a later load retries it\n",
			tex->name, Q_memprint( GC_MemHeapFreeBytes( )), (int)( tex - r_images ));
}

/* The table is full: world-pack slots registered for a pack that has since
 * been released (an earlier map of a multi-map episode) hold no texels and no
 * world surface points at them any more. Hand them back. Returns how many. */
static int R_GCReclaimStaleSlots( void )
{
	uint i;
	int n = 0;

	for( i = 1; i < r_numImages; i++ )
	{
		image_t *tex = &r_images[i];

		if( !tex->name[0] || tex->pixels[0] || tex->gc_packed_gen == r_gc_pack_gen )
			continue;
		if( !tex->gc_packed && !tex->gc_packed_aram )
			continue;
		R_GXForgetTexnum( i );
		GL_GCUnlinkSlot( tex );
		memset( tex, 0, sizeof( *tex ));
		n++;
	}
	while( r_numImages > 1 && !r_images[r_numImages - 1].name[0] )
		r_numImages--;
	r_gc_slots.reclaimed += n;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: texture table full: %d stale world-pack slots reclaimed\n", n );
	return n;
}

/* One line on the slot table and on every texture that came up short of
 * MEM1, so a capture log says when a texture lost its texels or its slot. */
void R_GCTextureSlotReport( const char *why )
{
	uint i, live = 0, packed = 0, stub = 0, short_mips = 0;
	size_t bytes = 0;
	char names[256];
	int used = 0, k;

	for( i = 1; i < r_numImages; i++ )
	{
		const image_t *tex = &r_images[i];

		if( !tex->name[0] )
			continue;
		live++;
		if( !tex->pixels[0] && ( tex->gc_packed || tex->gc_packed_aram ))
			packed++;
		bytes += tex->size;
		if( tex->gc_degraded == 2 )
			stub++;
		else if( tex->gc_degraded == 1 )
			short_mips++;
	}
	if( live > r_gc_slots.live_peak )
		r_gc_slots.live_peak = live;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: texture slots (%s) live=%u/%d table=%u peak=%u packed=%u "
		"degraded now=%u (2x2=%u short=%u) total degraded=%u failed=%u reclaimed=%u folded=%u resident=%s heap=%s\n",
		why, live, MAX_TEXTURES, r_numImages, r_gc_slots.peak, packed,
		stub + short_mips, stub, short_mips, r_gc_slots.degraded, r_gc_slots.failed,
		r_gc_slots.reclaimed, r_gc_slots.folded, Q_memprint( bytes ), Q_memprint( GC_MemHeapFreeBytes( )));
	names[0] = 0;
	for( k = 0; k < r_gc_degraded_count && used < (int)sizeof( names ) - 1; k++ )
		used += Q_snprintf( names + used, sizeof( names ) - used, "%s%s%s",
			k ? ", " : "", r_gc_degraded_names[k], r_gc_degraded_kind[k] == 2 ? " (2x2)" : "" );
	if( names[0] )
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: textures short of MEM1: %s%s\n",
			names, r_gc_slots.degraded > (uint)r_gc_degraded_count ? ", ..." : "" );
	/* Each map's list starts over; the totals stay for the session. */
	if( !Q_strcmp( why, "map loaded" ))
		r_gc_degraded_count = 0;
}

static void R_GCTextureSlots_f( void )
{
	R_GCTextureSlotReport( "console" );
}
#endif

/*
================
GL_UpdateTexSize

recalc image room
================
*/
void GAME_EXPORT GL_UpdateTexSize( int texnum, int width, int height, int depth )
{
	if( texnum <= 0 || texnum >= MAX_TEXTURES )
		return;

	image_t *tex = &r_images[texnum];
	int     numSides = FBitSet( tex->flags, TF_CUBEMAP ) ? 6 : 1;
	GL_SetTextureDimensions( tex, width, height, depth );
	tex->size = 0; // recompute now

	for( int i = 0; i < numSides; i++ )
	{
		for( int j = 0; j < Q_max( 1, tex->numMips ); j++ )
		{
			width = Q_max( 1, ( tex->width >> j ));
			height = Q_max( 1, ( tex->height >> j ));
			int texsize = GL_CalcTextureSize( width, height, tex->depth );
			tex->size += texsize;
		}
	}
}

/*
================
GL_LoadTexture
================
*/
/* The engine's "missing texture": 16x16 pink/black checker (4-texel cells), the same one the GL renderer makes at
 * init.  The GX renderer never built it, so every stub (tip-lean texture miss, unpacked world material, studio skin
 * without a bitmap) was texture 0 and drew as nothing / plain colour.  Built on first request. */
static int R_GXMakeDefaultChecker( void )
{
	static byte px[16 * 16 * 4];   /* kept: the texture may reference the caller buffer */
	int x, y;

	for( y = 0; y < 16; y++ )
	{
		for( x = 0; x < 16; x++ )
		{
			const qboolean pink = (( x >> 2 ) ^ ( y >> 2 )) & 1;
			byte *p = px + ( y * 16 + x ) * 4;

			p[0] = pink ? 255 : 0;
			p[1] = 0;
			p[2] = pink ? 255 : 0;
			p[3] = 255;
		}
	}
	{
		const int n = GL_CreateTexture( REF_DEFAULT_TEXTURE, 16, 16, px, TF_NOMIPMAP | TF_NEAREST );

		return n;
	}
}

int GAME_EXPORT GL_LoadTexture( const char *name, const byte *buf, size_t size, int flags )
{
	image_t *tex;
	uint    picFlags = 0;
	GC_FOLD_TEXNAME( name );

	if( !buf && !size && name && !Q_strcmp( name, REF_DEFAULT_TEXTURE ) && !tr.defaultTexture
		&& !GL_TextureForName( name ))
		return R_GXMakeDefaultChecker();

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )))
	{
#if XASH_GAMECUBE
		/* Stale v_* skins can sit in a reclaimed temppool as all-zero soft
		 * pixels (ava-play99-28). Hands/BMPs often have a black border — do
		 * not judge emptiness from the first 64 texels alone. */
		if( name[0] == '#' && Q_stristr( name, "models/v_" ) != NULL
			&& tex->pixels[0] && tex->width > 0 && tex->height > 0
			&& !tex->gc_gx_native )
		{
			const int n = tex->width * tex->height;
			int i, nonzero = 0;

			for( i = 0; i < n; i += 17 )
			{
				if( tex->pixels[0][i] != 0 )
				{
					nonzero = 1;
					break;
				}
			}
			if( !nonzero && n > 0 && tex->pixels[0][n / 2] != 0 )
				nonzero = 1;
			if( !nonzero )
			{
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: reload empty VM soft skin %s\n", name );
				GL_DeleteTexture( tex );
				tex = NULL;
			}
		}
		if( tex )
#endif
			return( tex - r_images );
	}

	if( FBitSet( flags, TF_NOFLIP_TGA ))
		SetBits( picFlags, IL_DONTFLIP_TGA );

	if( FBitSet( flags, TF_KEEP_SOURCE ) && !FBitSet( flags, TF_EXPAND_SOURCE ))
		SetBits( picFlags, IL_KEEP_8BIT );

	// set some image flags
	gEngfuncs.Image_SetForceFlags( picFlags );

	rgbdata_t *pic = gEngfuncs.FS_LoadImage( name, buf, size );
	if( !pic )
	{
		#if XASH_GAMECUBE
		if( name[0] == '#' && !Q_strnicmp( name + 1, "models/", 7 ))
		{
			static int gc_mdl_decode_failures;
			if( gc_mdl_decode_failures < 16 )
			{
				gc_mdl_decode_failures++;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G392 MDL image decode failed name=%s bytes=%u\n",
					name, (unsigned)size );
			}
		}
		#endif
		return 0;    // couldn't loading image
	}

	// allocate the new one
	tex = GL_AllocTexture( name, flags );
	if( !GL_ProcessImage( tex, pic ) || !GL_UploadTexture( tex, pic ))
	{
#if XASH_GAMECUBE
		R_GCNoteFailedLoad( tex );
#endif
		GL_DeleteTexture( tex );
		gEngfuncs.FS_FreeImage( pic ); // release source texture
		return 0;
	}

	gEngfuncs.FS_FreeImage( pic ); // release source texture

	// NOTE: always return texnum as index in array or engine will stop work !!!
	return tex - r_images;
}

#if XASH_GAMECUBE
/*
================
R_GCPackedTexture

A world texture from the map's pack: already GX CMPR with its mips, so it has
no soft pixels and nothing is converted. width and height are the whole
texture's; data holds its mips from level 1 when bytes is set, and the whole
chain, streamed from aram into the hot window on use, is bytes long.
Same name, same slot on the next map.
================
*/
int R_GCPackedTexture( const char *name, int width, int height, int levels, qboolean alpha, void *data, unsigned aram, unsigned bytes, unsigned low_shift )
{
	char    full[64];
	image_t *tex;

	Q_snprintf( full, sizeof( full ), "#wt/%s", name );
	if(( tex = GL_TextureForName( full )) == NULL )
		tex = GL_AllocTexture( full, TF_NOMIPMAP );
	tex->width = tex->srcWidth = width;
	tex->height = tex->srcHeight = height;
	tex->gc_packed = data;
	tex->gc_packed_hot = NULL;
	tex->gc_packed_aram = aram;
	tex->gc_packed_bytes = bytes;
	tex->gc_packed_low_shift = (byte)low_shift;
	tex->gc_packed_levels = (byte)levels;
	tex->gc_packed_alpha = (byte)alpha;
	tex->gc_packed_queued = false;
	tex->gc_packed_gen = r_gc_pack_gen;
	return tex - r_images;
}

/*
================
R_GCBakedCmprSkin

A studio skin the disc build already encoded as GX CMPR (STUDIO_NF_GC_CMPR in
a gc_studio companion).  The texels are copied into the studio skin window as
they are: no palette decode, no RGBA scratch, no encode at load.
Returns the texture number, 0 when there is no room for it.
================
*/
int R_GCBakedCmprSkin( const char *name, const byte *texels, int width, int height, qboolean masked )
{
	const size_t bytes = R_GXCmprBytes( width, height );
	const qboolean in_arena = r_gc_studio_skins_in_arena;
	image_t *tex;
	byte *dst;
	GC_FOLD_TEXNAME( name );

	if( !GL_CheckTexName( name ) || !texels || width < 8 || height < 8
		|| ( width & 7 ) || ( height & 7 ) || width > 1024 || height > 1024 )
		return 0;
	if(( tex = GL_TextureForName( name )) != NULL )
		return tex - r_images;
	tex = GL_AllocTexture( name, TF_NOMIPMAP );
	r_gc_studio_skins_in_arena = true;
	dst = (byte *)R_GCAllocStudioSkinOverflow( tex, bytes );
	r_gc_studio_skins_in_arena = in_arena;
	if( !dst )
		dst = (byte *)R_GCAllocMip( tex, 0, bytes );
	if( !dst )
	{
		static int baked_fail_logs;

		if( baked_fail_logs++ < 4 )
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: baked CMPR skin %s no room (%s, window left %s)\n",
				name, Q_memprint( bytes ), Q_memprint( Mod_GCStudioSkinRemaining( )));
		/* Unlink the slot again so a later load can retry. */
		{
			image_t **prev = &r_imagesHashTable[tex->hashValue];

			while( *prev && *prev != tex )
				prev = &( *prev )->nextHash;
			if( *prev )
				*prev = tex->nextHash;
		}
		memset( tex, 0, sizeof( *tex ));
		return 0;
	}
	memcpy( dst, texels, bytes );
	DCFlushRange( dst, (u32)bytes );
	tex->width = tex->srcWidth = width;
	tex->height = tex->srcHeight = height;
	tex->depth = 1;
	tex->alpha_pixels = NULL;
	tex->pixels[0] = (pixel_t *)dst;
	tex->gc_gx_native = true;
	tex->gc_gx_native_alpha = masked ? 1 : 0;
	tex->gc_gx_cmpr = 1;
	tex->numMips = 1;
	tex->size = bytes;
	{
		static int baked_logged;

		if( baked_logged++ < 4 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: baked CMPR skin %s %dx%d (%s)\n",
				name, width, height, Q_memprint( bytes ));
	}
	return tex - r_images;
}

/*
================
R_GCBakedGskSkin

A studio skin from a GxBake .gsk pack (gc_studio/<model>.gsk): texels already
GX-tiled in e->fmt (CI4/CI8 with a TLUT, CMPR, I4/I8, ...). They are read from
the pack straight into the studio skin window, the TLUT right after them; no
palette decode, no RGB565 build. The texture object is made at bind time with
gc_gsk_bind (R_GXNativeTexture). Returns the texture number, or 0 so the
caller falls back to the 8-bit skin in the model.
================
*/
int R_GCBakedGskSkin( const char *name, file_t *f, const gc_gsk_entry_t *e, unsigned texel_off, unsigned tlut_off, qboolean masked )
{
	const qboolean ci = ( e->fmt == GX_TF_CI4 || e->fmt == GX_TF_CI8 );
	const size_t texel_bytes = ( (size_t)e->texel_bytes + 31u ) & ~(size_t)31u;
	const size_t tlut_bytes = ci ? ( (size_t)e->tlut_bytes + 31u ) & ~(size_t)31u : 0;
	const size_t bytes = texel_bytes + tlut_bytes + sizeof( r_gc_gsk_trailer_t );
	const qboolean in_arena = r_gc_studio_skins_in_arena;
	image_t *tex;
	byte *dst;

	if( !GL_CheckTexName( name ) || !f || e->width < 8 || e->height < 8
		|| e->width > 1024 || e->height > 1024 )
		return 0;
	switch( e->fmt )
	{
	case GX_TF_I4: case GX_TF_I8: case GX_TF_IA4: case GX_TF_IA8:
	case GX_TF_RGB565: case GX_TF_RGB5A3: case GX_TF_CMPR:
	case GX_TF_CI4: case GX_TF_CI8:
		break;
	default:
		return 0;
	}
	/* Tiled size by hand: libogc's GX_GetTexBufferSize has no case for the
	 * CI formats and sizes them as 32 bytes a texel, which refused every CI
	 * skin. 4 bpp formats tile 8x8, 8 bpp 8x4, 16 bpp 4x4; a tile is 32 bytes. */
	{
		const qboolean bpp4 = ( e->fmt == GX_TF_I4 || e->fmt == GX_TF_CI4 || e->fmt == GX_TF_CMPR );
		const qboolean bpp8 = ( e->fmt == GX_TF_I8 || e->fmt == GX_TF_IA4 || e->fmt == GX_TF_CI8 );
		const uint tw = ( bpp4 || bpp8 ) ? 8 : 4, th = bpp4 ? 8 : 4;
		const uint need = (( e->width + tw - 1 ) / tw ) * (( e->height + th - 1 ) / th ) * 32u;

		if( e->texel_bytes < need )
			return 0;
	}
	if( ci && ( !e->tlut_bytes || e->tlut_fmt > GX_TL_RGB5A3 || e->tlut_entries < 16
		|| e->tlut_entries > 256 || ( e->tlut_entries & 15 ) || e->tlut_bytes < e->tlut_entries * 2u ))
		return 0;
	if(( tex = GL_TextureForName( name )) != NULL )
		return tex - r_images;

	tex = GL_AllocTexture( name, TF_NOMIPMAP );
	r_gc_studio_skins_in_arena = true;
	dst = (byte *)R_GCAllocStudioSkinOverflow( tex, bytes );
	r_gc_studio_skins_in_arena = in_arena;
	if( !dst )
		dst = (byte *)R_GCAllocMip( tex, 0, bytes );
	if( !dst )
	{
		static int gsk_fail_logs;

		if( gsk_fail_logs++ < 4 )
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: gsk skin %s no room (%s, window left %s)\n",
				name, Q_memprint( bytes ), Q_memprint( Mod_GCStudioSkinRemaining( )));
		/* Unlink the slot again so the fallback load can take the name. */
		{
			image_t **prev = &r_imagesHashTable[tex->hashValue];

			while( *prev && *prev != tex )
				prev = &( *prev )->nextHash;
			if( *prev )
				*prev = tex->nextHash;
		}
		memset( tex, 0, sizeof( *tex ));
		return 0;
	}
	tex->pixels[0] = (pixel_t *)dst;	/* GL_DeleteTexture frees it from here on */
	DCInvalidateRange( dst, (u32)bytes );
	if( gEngfuncs.fsapi->Seek( f, (fs_offset_t)texel_off, SEEK_SET ) != 0
		|| gEngfuncs.fsapi->Read( f, dst, e->texel_bytes ) != (fs_offset_t)e->texel_bytes
		|| ( ci && ( gEngfuncs.fsapi->Seek( f, (fs_offset_t)tlut_off, SEEK_SET ) != 0
			|| gEngfuncs.fsapi->Read( f, dst + texel_bytes, e->tlut_bytes ) != (fs_offset_t)e->tlut_bytes )))
	{
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: gsk skin %s short read\n", name );
		GL_DeleteTexture( tex );
		return 0;
	}
	{
		r_gc_gsk_trailer_t *tr = (r_gc_gsk_trailer_t *)( dst + bytes - sizeof( r_gc_gsk_trailer_t ));

		tr->fmt = e->fmt;
		tr->tlut_fmt = ci ? e->tlut_fmt : 0;
		tr->tlut_entries = ci ? e->tlut_entries : 0;
		tr->tlut_offset = (uint)texel_bytes;
	}
	DCFlushRange( dst, (u32)bytes );
	tex->width = tex->srcWidth = e->width;
	tex->height = tex->srcHeight = e->height;
	tex->depth = 1;
	tex->alpha_pixels = NULL;
	tex->gc_gx_native = true;
	tex->gc_gx_native_alpha = ( masked || FBitSet( e->flags, GC_GSK_FLAG_ALPHA )) ? 1 : 0;
	tex->gc_gx_cmpr = R_GC_GSK;
	tex->numMips = 1;
	tex->size = bytes;
	{
		static int gsk_logged;

		if( gsk_logged++ < 16 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: gsk skin %s %dx%d fmt=%d tlut=%d (%s)\n",
				name, e->width, e->height, e->fmt, ci ? e->tlut_entries : 0, Q_memprint( bytes ));
	}
	return tex - r_images;
}

/* The pack's memory is going: nothing may bind into it. */
void R_GCPackedRelease( void )
{
	uint i;

	if( ++r_gc_pack_gen == 0 )
		r_gc_pack_gen = 1;

	for( i = 0; i < r_numImages; i++ )
	{
		r_images[i].gc_packed = NULL;
		r_images[i].gc_packed_hot = NULL;
		r_images[i].gc_packed_queued = false;
	}
}
#endif

/*
================
GL_LoadTextureArray
================
*/
int GAME_EXPORT GL_LoadTextureArray( const char **names, int flags )
{
	return 0;
}

/*
================
GL_LoadTextureFromBuffer
================
*/
int GAME_EXPORT GL_LoadTextureFromBuffer( const char *name, rgbdata_t *pic, texFlags_t flags, qboolean update )
{
	image_t *tex;
	GC_FOLD_TEXNAME( name );

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )) && !update )
		return( tex - r_images );

	// couldn't loading image
	if( !pic )
		return 0;

#if XASH_GAMECUBE
	// low-memory path: clamp oversized textures during upload to reduce pressure
	// GL_SetTextureDimensions and GL_UploadTexture handle the clamping without
	// mutating the source pic buffer, so no need to alter pic->width/height here
#endif

	if( update )
	{
		if( tex == NULL )
			gEngfuncs.Host_Error( "%s: couldn't find texture %s for update\n", __func__, name );
		SetBits( tex->flags, flags );
	}
	else
	{
		// allocate the new one
		tex = GL_AllocTexture( name, flags );
	}

	if( !GL_ProcessImage( tex, pic ) || !GL_UploadTexture( tex, pic ))
	{
#if XASH_GAMECUBE
		/* The slot is still linked in the hash table: zeroing it in place cut
		 * the bucket's chain at this slot, so every texture hashed behind it
		 * was no longer found by name and loaded again into a new slot (and
		 * new MEM1) on its next request. Unlink and free it properly. */
		R_GCNoteFailedLoad( tex );
		R_GXForgetTexnum( tex - r_images );
		GL_DeleteTexture( tex );
#else
		memset( tex, 0, sizeof( image_t ));
#endif
		return 0;
	}

	return( tex - r_images );
}

/*
================
GL_CreateTexture

creates texture from buffer
================
*/
int GAME_EXPORT GL_CreateTexture( const char *name, int width, int height, const void *buffer, texFlags_t flags )
{
	int       datasize = 1;
	rgbdata_t r_empty;

	if( FBitSet( flags, TF_ARB_16BIT ))
		datasize = 2;
	else if( FBitSet( flags, TF_ARB_FLOAT ))
		datasize = 4;

	memset( &r_empty, 0, sizeof( r_empty ));
	r_empty.width = width;
	r_empty.height = height;
	r_empty.type = PF_RGBA_32;
	r_empty.size = r_empty.width * r_empty.height * datasize * 4;
	r_empty.buffer = (byte *)buffer;

	// clear invalid combinations
	ClearBits( flags, TF_TEXTURE_3D );

	// if image not luminance and not alphacontrast it will have color
	if( !FBitSet( flags, TF_LUMINANCE ) && !FBitSet( flags, TF_ALPHACONTRAST ))
		SetBits( r_empty.flags, IMAGE_HAS_COLOR );

	if( FBitSet( flags, TF_HAS_ALPHA ))
		SetBits( r_empty.flags, IMAGE_HAS_ALPHA );

	if( FBitSet( flags, TF_CUBEMAP ))
	{
		return 0;
	}

	// low-memory path: reduce dimensions of internal textures to reduce pressure
	// Internal textures (default, particle, white, gray, black) are small utility
	// textures; clamping to 64x64 in quality 0 saves memory without visual impact
#if XASH_GAMECUBE
	/* Not fonts: this keeps the caller's buffer and only shrinks the declared
	 * size, so a 256-wide font atlas was read with a 64-pixel stride and drew
	 * sheared, unreadable glyphs (the intro credits). */
	if( GC_GetVisualQuality() == 0 && Q_strcmp( name, "*cintexture" ) && !FBitSet( flags, TF_FONT ))
	{
		if( r_empty.width > 64 ) r_empty.width = 64;
		if( r_empty.height > 64 ) r_empty.height = 64;
		// recompute size after clamping to match new dimensions
		r_empty.size = r_empty.width * r_empty.height * datasize * 4;
	}
#endif

	int texnum = GL_LoadTextureInternal( name, &r_empty, flags );

#if XASH_GAMECUBE
	if( texnum > 0 && !Q_strcmp( name, "*cintexture" ))
	{
		image_t *cin = R_GetTexture( texnum );

		cin->width = width;
		cin->height = height;
		cin->srcWidth = width;
		cin->srcHeight = height;
	}
#endif

	if( !Q_strcmp( name, REF_DEFAULT_TEXTURE ))
		tr.defaultTexture = texnum;
	else if( !Q_strcmp( name, REF_PARTICLE_TEXTURE ))
		tr.particleTexture = texnum;
	else if( !Q_strcmp( name, REF_WHITE_TEXTURE ))
		tr.whiteTexture = texnum;
	else if( !Q_strcmp( name, REF_GRAY_TEXTURE ))
		tr.grayTexture = texnum;
	else if( !Q_strcmp( name, REF_BLACK_TEXTURE ))
		tr.blackTexture = texnum;

	return texnum;
}

/*
================
GL_CreateTextureArray

creates texture array from buffer
================
*/
int GAME_EXPORT GL_CreateTextureArray( const char *name, int width, int height, int depth, const void *buffer, texFlags_t flags )
{
	return 0;
}

/*
================
GL_FindTexture
================
*/
int GAME_EXPORT GL_FindTexture( const char *name )
{
	image_t *tex;
	GC_FOLD_TEXNAME( name );

	if( !GL_CheckTexName( name ))
		return 0;

	// see if already loaded
	if(( tex = GL_TextureForName( name )))
		return( tex - r_images );

	return 0;
}

/*
================
GL_FreeTexture
================
*/
void GAME_EXPORT GL_FreeTexture( unsigned int texnum )
{
	// number 0 it's already freed
	if( texnum <= 0 )
		return;
	R_GXReleaseCinematicTexture( texnum );
	R_GXReleaseMenuBackgroundTexture( texnum );
	R_GXForgetTexnum( texnum );

	GL_DeleteTexture( &r_images[texnum] );
}

/*
================
GL_ProcessTexture
================
*/
void GAME_EXPORT GL_ProcessTexture( int texnum, float gamma, int topColor, int bottomColor )
{
	int flags = 0;

	if( texnum <= 0 || texnum >= MAX_TEXTURES )
		return; // missed image
	image_t *image = &r_images[texnum];

#if XASH_GAMECUBE
	// quality 0 (low-memory): skip post-processing to reduce CPU and memory pressure
	if( GC_GetVisualQuality() == 0 )
	{
		gEngfuncs.Con_Reportf( "GC-Q0: %s skipping post-process for %s\n", __func__, image->name );
		return;
	}
#endif

	// select mode
	if( gamma != -1.0f )
	{
		flags = IMAGE_LIGHTGAMMA;
	}
	else if( topColor != -1 && bottomColor != -1 )
	{
		flags = IMAGE_REMAP;
	}
	else
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: bad operation for %s\n", __func__, image->name );
		return;
	}

	if( !image->original )
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: no input data for %s\n", __func__, image->name );
		return;
	}

	if( ImageCompressed( image->original->type ))
	{
		gEngfuncs.Con_Printf( S_ERROR "%s: can't process compressed texture %s\n", __func__, image->name );
		return;
	}

	// all the operations makes over the image copy not an original
	rgbdata_t *pic = gEngfuncs.FS_CopyImage( image->original );

	// we need to expand image into RGBA buffer
	if( pic->type == PF_INDEXED_24 || pic->type == PF_INDEXED_32 )
		flags |= IMAGE_FORCE_RGBA;

	gEngfuncs.Image_Process( &pic, topColor, bottomColor, flags, 0.0f );

	GL_UploadTexture( image, pic );

	gEngfuncs.FS_FreeImage( pic );
}

/*
================
R_TexMemory

return size of all uploaded textures
================
*/
int R_TexMemory( void )
{
	int total = 0;
#if XASH_GAMECUBE
	int quality = GC_GetVisualQuality();
#else
	int quality = 1;
#endif

	for( int i = 0; i < r_numImages; i++ )
	{
		total += r_images[i].size;
		// account for alpha pixel buffers in memory total
		if( r_images[i].alpha_pixels )
		{
			int w = r_images[i].width;
			int h = r_images[i].height;
			total += w * h * sizeof( pixel_t );
		}
	}

#if XASH_GAMECUBE
	// quality 0 (low-memory) path: report reduced memory footprint
	if( quality == 0 )
	{
		gEngfuncs.Con_Reportf( "GC-Q0 tex memory: %s\n", Q_memprint( total ));
	}
#endif

	return total;
}

/*
==============================================================================

INTERNAL TEXTURES

==============================================================================
*/
/*
==================
R_InitDlightTexture
==================
*/
void R_InitDlightTexture( void )
{
	rgbdata_t r_image;
	int dlightSize;

	if( tr.dlightTexture != 0 )
		return; // already initialized

#if !defined( BLOCK_SIZE )
#define BLOCK_SIZE 16
#endif

	// low-memory path: use smaller dlight texture to reduce memory pressure
#if XASH_GAMECUBE
	if( GC_GetVisualQuality() == 0 )
		dlightSize = 16;
	else
#endif
		dlightSize = Q_max( BLOCK_SIZE, 32 );

	memset( &r_image, 0, sizeof( r_image ));
	r_image.width = dlightSize;
	r_image.height = dlightSize;
	r_image.flags = IMAGE_HAS_COLOR;
	r_image.type = PF_RGBA_32;
	r_image.size = r_image.width * r_image.height * 4;

	tr.dlightTexture = GL_LoadTextureInternal( "*dlight", &r_image, TF_NOMIPMAP | TF_CLAMP | TF_ATLAS_PAGE );
}

/*
===============
R_TextureList_f
===============
*/
void R_TextureList_f( void )
{
	image_t *image;
	int     i, texCount, bytes = 0;

	gEngfuncs.Con_Printf( "\n" );
	gEngfuncs.Con_Printf( " -id-   -w-  -h-     -size- -fmt- -type- -data-  -encode- -wrap- -depth- -name--------\n" );

	for( i = texCount = 0, image = r_images; i < r_numImages; i++, image++ )
	{
		if( !image->pixels )
			continue;

		bytes += image->size;
		texCount++;

		gEngfuncs.Con_Printf( "%4i: ", i );
		gEngfuncs.Con_Printf( "%4i %4i ", image->width, image->height );
		gEngfuncs.Con_Printf( "%12s ", Q_memprint( image->size ));

		if( image->flags & TF_NORMALMAP )
			gEngfuncs.Con_Printf( "normal  " );
		else
			gEngfuncs.Con_Printf( "diffuse " );

		if( image->flags & TF_CLAMP )
			gEngfuncs.Con_Printf( "clamp  " );
		else if( image->flags & TF_BORDER )
			gEngfuncs.Con_Printf( "border " );
		else
			gEngfuncs.Con_Printf( "repeat " );
		gEngfuncs.Con_Printf( "   %d  ", image->depth );
		gEngfuncs.Con_Printf( "  %s\n", image->name );
	}

	gEngfuncs.Con_Printf( "---------------------------------------------------------\n" );
	gEngfuncs.Con_Printf( "%i total textures\n", texCount );
	gEngfuncs.Con_Printf( "%s total memory used\n", Q_memprint( bytes ));
	gEngfuncs.Con_Printf( "\n" );
}

/*
===============
R_InitImages
===============
*/
void R_InitImages( void )
{
#if XASH_GAMECUBE
	gEngfuncs.Con_Reportf( "Xash3D GameCube: renderer images init begin\n" );
#endif
	memset( r_images, 0, sizeof( r_images ));
	memset( r_imagesHashTable, 0, sizeof( r_imagesHashTable ));
	r_numImages = 0;
#if XASH_GAMECUBE
	gEngfuncs.Con_Reportf( "Xash3D GameCube: renderer images tables clear\n" );
#endif

	// create unused 0-entry
	Q_strncpy( r_images->name, "*unused*", sizeof( r_images->name ));
	r_images->hashValue = COM_HashKey( r_images->name, TEXTURES_HASH_SIZE );
	r_images->nextHash = r_imagesHashTable[r_images->hashValue];
	r_imagesHashTable[r_images->hashValue] = r_images;
	r_numImages = 1;
#if XASH_GAMECUBE
	gEngfuncs.Con_Reportf( "Xash3D GameCube: renderer images unused ready\n" );
#endif

	// validate cvars

#if XASH_GAMECUBE
	gEngfuncs.Con_Reportf( "Xash3D GameCube: renderer images command begin\n" );
#endif
	gEngfuncs.Cmd_AddCommand( "texturelist", R_TextureList_f, "display loaded textures list" );
#if XASH_GAMECUBE
	gEngfuncs.Cmd_AddCommand( "gc_texslots", R_GCTextureSlots_f, "texture slot table and textures short of MEM1" );
#endif
#if XASH_GAMECUBE
	gEngfuncs.Con_Reportf( "Xash3D GameCube: renderer images command ready\n" );
#endif
}

#if XASH_GAMECUBE
/*
===============
R_GcFreeMenuImages

Drop menu/UI textures so MEM1 can absorb a retail BSP load after the main menu.
Keeps builtin/world textures intact.
===============
*/
void R_GcFreeMenuImages( void )
{
	image_t *tex;
	int     i;
	int     freed = 0;

	for( i = 1, tex = r_images + 1; i < (int)r_numImages; i++, tex++ )
	{
		qboolean is_menu = false;

		if( !tex->pixels[0] && !tex->name[0] )
			continue;
		if( tex->name[0] == '*' )
			continue; /* builtin / cinematic slots */
		/* Studio soft skins are "#models/.../*.mdl" with TF_NOMIPMAP. TF_IMAGE
		 * is (TF_NOMIPMAP|TF_CLAMP), so FBitSet(flags, TF_IMAGE) is true for
		 * NOMIPMAP alone and previously deleted nihilanth skins — sky/HUD then
		 * reused tex=31.. (probe 20261105-084745). */
		if( tex->name[0] == '#' && !Q_strnicmp( tex->name + 1, "models/", 7 ))
			continue;
		if( tex->name[0] == '#' && Q_strstr( tex->name, "_stb_font" ))
			is_menu = true;
		else if( FBitSet( tex->flags, TF_FONT ))
			is_menu = true;
		else if( !Q_strnicmp( tex->name, "resource/", 9 )
			|| !Q_strnicmp( tex->name, "gfx/shell/", 10 ))
			is_menu = true;
		else if(( tex->flags & (TF_NOMIPMAP | TF_CLAMP) ) == (TF_NOMIPMAP | TF_CLAMP)
			&& ( !Q_strnicmp( tex->name, "gfx/", 4 )
				|| !Q_strnicmp( tex->name, "resource/", 9 )
				|| tex->name[0] == '#' ))
			is_menu = true;
		if( !is_menu )
			continue;

		GL_DeleteTexture( tex );
		freed++;
	}

	R_GXReleaseMenuBackgroundTexture( 0 );

	gEngfuncs.Con_Reportf( "Xash3D GameCube: freed %d menu/UI textures for map load\n", freed );
}
#endif

/*
===============
R_ShutdownImages
===============
*/
void R_ShutdownImages( void )
{
	gEngfuncs.Cmd_RemoveCommand( "texturelist" );
#if XASH_GAMECUBE
	gEngfuncs.Cmd_RemoveCommand( "gc_texslots" );
#endif

	image_t *tex;
	int     i;
	for( i = 0, tex = r_images; i < r_numImages; i++, tex++ )
		GL_DeleteTexture( tex );

#if XASH_GAMECUBE
	R_GXSkinReset();
#endif
	memset( tr.lightmapTextures, 0, sizeof( tr.lightmapTextures ));
	memset( r_imagesHashTable, 0, sizeof( r_imagesHashTable ));
	memset( r_images, 0, sizeof( r_images ));
	r_numImages = 0;
}
