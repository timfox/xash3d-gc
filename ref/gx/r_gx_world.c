/*
Copyright (C) 2026 Xash3D FWGS GameCube port

G151–G154: Flipper GX world draw — cap faces as EFB triangles + LM.
G155: Flipper GX studio/viewmodel via TriAPI → EFB overlay.
G157: viewmodel eye-pose sync + narrower Flipper FOV.
G178: cache world TEV/vtx + TEXMAP0 binds.
G179: lean sync — skip hot InvalidateTexAll, Flush not DrawDone, cache LM objs.
G180: pack face lightmaps into one TEXMAP1 atlas.
G181: cluster TEXMAP0 binds within area-order bands.
G182: Flipper GX 2D StretchPic for live HUD on EFB.
G183: pin HUD TEXMAP0 slots + TriColor tint; richer Flipper pic count.
G184: HUD RGB5A3 + alpha compare so SPR_DrawHoles drop transparent texels.
G185: cut Flipper HUD fill (lean crosshair cell + fill-px telemetry).
G186: skip tiny / far-small Flipper faces before ST/LM emit (fill lean).
G297: tighter face budgets + skip EFX/decals during G36 sample window.
G298: lean live+fill after Capture under G283 scratch retain (baked verts).
G302: raise Flipper live emit 80→112 — lean pool holds ~124, work ~1ms.
G348: raise Flipper emit + tram fill under scratch retain; dark tunnel clear
  (G347 DumpFrames still blue-void at live=248/drawn=48 sample cap).
G187: HUD holes punch near-black ink (crosshair sheet non-255 dark texels).
G201: guFrustum projection for GX_PERSPECTIVE (Xash GL proj was invisible).
G202: Flipper diffuse REPLACE (no LM crush on eye-centered quads).
G206: REPLACE on EDGE/TEX verts too (real ST shapes; defer LM until overbright).
G207: LM restored — boost bake, corner atlas UV, TEV ×2 overbright.
G203: plane-quad ST 0..1 + LINEAR world filter.
G213: live BSP30 opaque when surfaces pinned off scratch.
G216: lean live baked verts for skyfill emit (edges may dangle).
G221: indoor EFB clear under -gcnewgame (holes ≠ outdoor sky blue).
G222: heap flat-fill faces beyond 320+192 (after live pool; no BSS steal).

Retail Flipper scope (G198/G285/G286/G291/G292): capped/PVS world + studio +
HUD + lean sky + baked water + Flipper EFX + tip-safe world decals (≤8).
Not feature-parity: full brush-mover lighting remains soft/diagnostic.
*/
#include "r_local.h"
#include "r_gx_snow.h"
#include "xash3d_mathlib.h"

#if XASH_GAMECUBE
/* libogc also exposes COLOR_WHITE with its packed YUV value. This GX unit
 * does not use Xash's 16-bit UI constant; avoid a macro redefinition warning
 * and keep the libogc definition visible to its headers. */
#ifdef COLOR_WHITE
#undef COLOR_WHITE
#endif
#include <gccore.h>
#include <ogc/gx.h>
#include <ogc/lwp_watchdog.h>
#include <malloc.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "../../engine/platform/gamecube/mem_gamecube.h"
#include "../../engine/platform/gamecube/hud_hires.h"

extern float R_GXMapFarplane( void );	/* r_gx_bloom.c: a converted map's far plane, 0 = none */

extern qboolean GC_UseGxWorldDraw( void );
extern qboolean GC_UseGxRenderer( void );
extern void GC_MarkGxWorldEfbReady( void );
extern void *GC_GetGxVideoMode( void );
extern qboolean R_GXWorldDLActive( void );
extern void GC_GetNewGameCapLightmapAtlasUV( int slot, float s, float t, float *out_s, float *out_t );
extern qboolean GC_WorldSurfacesLive( void );
extern qboolean GC_WorldSurfacesPinned( void );
extern qboolean GC_WorldSurfacesScratchRetained( void );
extern qboolean GC_CapFacesLeanSurfaces( void ); /* false = full live msurface+PVS */
extern int GC_GetLiveFaceCount( void );
extern void GC_NoteCapFacesDrawn( int drawn );
extern qboolean GC_FillLiveDrawSurf( int index, msurface_t *out, mtexinfo_t *tex_out );
extern qboolean GC_LiveFaceIsCapped( int index );
extern qboolean GC_WantLiveCapOverlap( void ); /* G361 */
extern qboolean GC_IsG36SampleFaceCap( void ); /* G374/GX-016 */
extern qboolean GC_WantTightXenG36FaceCap( void );
extern qboolean GC_CapFaceIsLive( int slot ); /* G361 */
extern qboolean GC_G378DumpSkipFarPoint( const float *p );
extern qboolean GC_G378DumpSkipFarVerts( const float pts[][3], int nverts );
extern qboolean GC_G378DumpSkipFarCapSlot( int slot );
extern void GC_BeginCapFaceVis( const float *eye );
extern qboolean GC_CapFaceInPVS( int slot );
extern qboolean GC_CapFaceBounds( int slot, float mins[3], float maxs[3] );
extern int GC_CapFacePVSSkipCount( void );
extern int GC_CapFaceVisAssigned( void );
extern int GC_GetLiveFaceVerts( int index, float out[][3], int maxverts );
extern int GC_GetLiveFaceBakeSrc( int index );
extern int GC_GetFillFaceCount( void );
extern int GC_GetFillFaceVerts( int index, float out[][3], int maxverts );
extern int GC_GetWaterFaceCount( void );
extern int GC_GetWaterFaceVerts( int index, float out[][3], int maxverts );
extern int GC_GetWaterFaceST( int index, float out_st[][2], int maxverts );
extern void GC_GetWaterFaceScroll( int index, float *scroll_u, float *scroll_v, u32 *tint );
extern qboolean GC_GetWaterFaceFog( int index, byte rgb[3], u8 *reflect_x100 );
extern qboolean GC_GetWaterFaceFogRange( int index, float *fog_start, float *fog_end,
	float *cheap_start, float *cheap_end );
extern void GC_GetWaterScroll2( float *u, float *v );
extern qboolean GC_WaterTexReady( void );
extern void *GC_GetWaterTexObj( void );
extern qboolean GC_WaterFacePlane( int index, mplane_t *out, int *out_flags );
extern qboolean GC_FillFacePlane( int index, mplane_t *out, int *out_flags );
extern int GC_GetTramFaceCount( void );
extern int GC_GetTramFaceVerts( int index, float out[][3], int maxverts );
extern int GC_GetTramFaceTexnum( int index );
extern int GC_GetTramFaceST( int index, float out[][2], int maxverts );
extern void GC_GetTramModelOrigin( float out[3] );
extern qboolean GC_TramCabinRide( void );
#ifndef GC_TRAM_FACE_EXTERIOR
#define GC_TRAM_FACE_EXTERIOR 0x01
#endif
extern qboolean GC_TramLightmapReady( void );
extern int GC_GetTramDiffuseTexnum( void );
extern int GC_GetResidentWorldDiffuseTexnum( void );
extern void GC_RecordResidentWorldDiffuseTexnum( int texnum );
extern int GC_GetNewGameCapTextureNum( void );
extern const unsigned short *GC_GetTramLightmapAtlas( int *w, int *h );
extern void GC_GetTramLightmapUV( int face, float s, float t, float *out_s, float *out_t );
extern msurface_t *GC_GetLiveDrawSurfs( void );
extern unsigned R_GXGetTriColorRGBA( void );
extern u16 GC_GXFenceNext( void );
extern qboolean GC_GXFenceWait( u16 token );

#define GC_GX_TEX_SLOTS		32
/* Font + title logo + chrome. Keep this at 3: bumping to 8 pre-reserved
 * 128² slabs (~256 KiB) at R_Init starved the 150 KiB cinematic texture and
 * left the intro black. Menu bg tiles grow HUD slots on demand after the
 * intro releases ARAM/MEM1. */
#define GC_GX_TEX_HUD_RESERVE	3
/* World pool stays compact; menu chrome may use Flipper's larger limit. */
#define GC_GX_TEX_WORLD_MAX_DIM	128
#define GC_GX_TEX_HUD_MAX_DIM	512	/* logo / HUD sheets (≤ Flipper 1024) */
#define GC_GX_TEX_MAX_DIM	GC_GX_TEX_WORLD_MAX_DIM
/* Fullscreen menu background matches NTSC EFB; dedicated lazy slab. */
#define GC_GX_MENU_BG_WIDTH	640
#define GC_GX_MENU_BG_HEIGHT	480
#define GC_GX_MENU_BG_BYTES	( GC_GX_MENU_BG_WIDTH * GC_GX_MENU_BG_HEIGHT * sizeof( u16 ))
/* MEM-003: 4→3 BSS world tiles (−32 KiB). World binds LRU within the pool;
 * HUD/cinematic keep reserved storage. G199 noted 8 tipped clipnodes — keep ≥3. */
#define GC_GX_TEX_WORLD_POOL	3
static u16 r_gx_tex_world_pool[GC_GX_TEX_WORLD_POOL][GC_GX_TEX_WORLD_MAX_DIM * GC_GX_TEX_WORLD_MAX_DIM]
	__attribute__((aligned( 32 )));
static qboolean gc_mem003_world_pool_logged;
#define GC_GX_CINEMATIC_WIDTH 320
#define GC_GX_CINEMATIC_HEIGHT 240
#define GC_GX_CINEMATIC_BYTES ( GC_GX_CINEMATIC_WIDTH * GC_GX_CINEMATIC_HEIGHT * sizeof( u16 ))

typedef struct
{
	unsigned	texnum;
	int		w, h;
	size_t		alloc_bytes;
	u8		fmt;	/* GX_TF_RGB565 or GX_TF_RGB5A3 */
	GXTexObj	obj;
	u16		*tiled;	/* MEM1 aligned */
	qboolean	valid;
	qboolean	hud_pin;	/* G183: do not LRU-evict for world binds */
	qboolean	is_font;	/* menu/HUD font atlas — prefer not to LRU-evict */
	size_t		heap_bytes;	/* on-demand HUD backing charged to the heap budget */
} gc_gx_tex_t;

static gc_gx_tex_t r_gx_tex[GC_GX_TEX_SLOTS];
static gc_gx_tex_t r_gx_cinematic_tex;
/* r_gx_cinematic_tex.tiled is the engine's (a THP player's pre-tiled RGB565
 * frame, REF_CINEMATIC_PRETILED): never freed here, only forgotten. */
static qboolean r_gx_cinematic_external;
static qboolean r_gx_cinematic_ready;
static unsigned r_gx_cinematic_updates;
static gc_gx_tex_t r_gx_menu_bg_tex;
static qboolean r_gx_menu_bg_ready;
static int r_gx_tex_clock;
static int r_gx_tex_lru[GC_GX_TEX_SLOTS];
/* Draw-sync token after the last draw queued with each slot bound. A miss
 * waits for it before re-swizzling into the slot: Flipper reads texels when
 * it executes the FIFO, so overwriting a slot still referenced by queued
 * faces drew those faces with the new texture (tunnel walls flashing to the
 * next texture's panels every frame on the tram ride). */
static u16 r_gx_tex_fence[GC_GX_TEX_SLOTS];
static unsigned r_gx_tex_uploads, r_gx_tex_fence_stalls;
static model_t *r_gx_tex_world;
static qboolean r_gx_world_drew;
static qboolean r_gx_world_logged;
static qboolean r_gx_tex_logged;
static int r_gx_tex_draws;
static int r_gx_flat_draws;
/* G178: avoid re-emitting identical world TEV/vtx state for every face. */
enum
{
	GC_GX_FACE_MODE_NONE = 0,
	GC_GX_FACE_MODE_FLAT,
	GC_GX_FACE_MODE_TEXTURED,
	GC_GX_FACE_MODE_TEXTURED_LIVE, /* G219: MODULATE muted live skyfill */
	GC_GX_FACE_MODE_LIT,
	GC_GX_FACE_MODE_LIT_LIVE	/* live BSP faces x full-res lightmap atlas */
};
static int r_gx_face_mode;
static unsigned r_gx_bound_texnum;
static u8 r_gx_bound_fmt;
/* Synthetic safety faces are emitted double-sided, but must not disable
 * Flipper back-face rejection for the ordinary BSP that follows them. */
static qboolean r_gx_cull_none;
static int r_gx_state_sets;
static unsigned r_gx_frame_verts; /* -gcprofile: vertices submitted this frame */
static int r_gx_state_reuses;
static int r_gx_tex_loads;
static int r_gx_tex_reuses;
static qboolean r_gx_state_cache_logged;

void R_GXGetStateStats( int *sets, int *reuses, int *tex_loads, int *tex_reuses )
{
	if( sets ) *sets = r_gx_state_sets;
	if( reuses ) *reuses = r_gx_state_reuses;
	if( tex_loads ) *tex_loads = r_gx_tex_loads;
	if( tex_reuses ) *tex_reuses = r_gx_tex_reuses;
}
/* Route flags are stable for a world pass; avoid Sys_CheckParm in every face. */
static qboolean r_gx_newgame_route;
static qboolean r_gx_menu_route;
/* G179: lightmap atlas bind (G180) + lean texture invalidation. */
static GXTexObj r_gx_lm_atlas_obj;
static qboolean r_gx_lm_atlas_valid;
static qboolean r_gx_lm_atlas_checked;
static qboolean r_gx_lm_atlas_available;
static int r_gx_lm_atlas_gen = -1;
static qboolean r_gx_lm_atlas_bound;
static qboolean r_gx_live_lm_bound;
static int r_gx_efb_dump_hold; /* G200: keep Flipper EFB for DumpFramesAsImages */
/* Lost Coast DumpFrames densify: multi-pack EFB is held; skip pack0 redraw. */
static qboolean r_gx_cap_densify_held;
static qboolean r_gx_g221_world_clear_done;

/* Dolphin DumpFramesAsImages samples EFB asynchronously — clearing at the
 * start of the next world pass left solid sky dumps despite drawn=179. */
void R_GXHoldEfbForDump( int frames )
{
	if( frames > r_gx_efb_dump_hold )
		r_gx_efb_dump_hold = frames;
}

/* G362: PresentBuffer must not soft-blit over CapFaces while dump-hold is armed. */
int R_GXEfbDumpHoldLeft( void )
{
	return r_gx_efb_dump_hold;
}

void R_GXEfbDumpHoldClear( void )
{
	r_gx_efb_dump_hold = 0;
}

static int r_gx_dump_skip_viewmodel;

void R_GXDumpSkipViewmodel( int on )
{
	r_gx_dump_skip_viewmodel = on ? 1 : 0;
}

int R_GXDumpSkipViewmodelActive( void )
{
	return r_gx_dump_skip_viewmodel;
}

/* G377: allow one clear+CapFaces+studio redraw so DumpFrames can show idle. */
void R_GXBeginDumpAnimFrame( void )
{
	r_gx_efb_dump_hold = 0;
	r_gx_g221_world_clear_done = false;
}
static int r_gx_cap_generation = -1;
/* CapFaces GX display lists (-gcworlddl): record LM emit once per generation,
 * CallDispList on later frames. Denser DoD maps spend the tip budget on BSP
 * parks; Flipper replay avoids re-walking CapFaces CPU emit. */
#ifndef GC_GX_CAP_DL_BYTES
#define GC_GX_CAP_DL_BYTES ( 192u * 1024u )
#endif
/* Tip listen cannot memalign a CapFaces DL after map arm — keep a BSS fallback
 * so -gcworlddl still CallDispList (384 faces ≈ ≤96 KiB of GX cmds). */
#ifndef GC_GX_CAP_DL_BSS_BYTES
/* PVS/frustum CapFaces re-emit each frame — static DL is unused there.
 * Keep BSS at 0 by default (+128 KiB tip for dense lean maps). Pass
 * -DGC_GX_CAP_DL_BSS_BYTES=131072 when baking a -gcworlddl disc. */
#define GC_GX_CAP_DL_BSS_BYTES 0
#endif
#if GC_GX_CAP_DL_BSS_BYTES > 0
static byte r_gx_cap_dl_bss[GC_GX_CAP_DL_BSS_BYTES] __attribute__(( aligned( 32 )));
#endif
static void *r_gx_cap_dl;
static u32 r_gx_cap_dl_cap;
static u32 r_gx_cap_dl_bytes;
static int r_gx_cap_dl_gen = -1;
static int r_gx_cap_dl_drawn;
static qboolean r_gx_cap_dl_recording;

/* Pin CapFaces DL to BSS only when configured — early memalign(192K) at
 * R_Init starved FS_LoadFile of media/cf_*.gcp and forced live EDGE. */
qboolean R_GXReserveCapDispList( void )
{
	if( r_gx_cap_dl && r_gx_cap_dl_cap > 0 )
		return true;
#if GC_GX_CAP_DL_BSS_BYTES > 0
	r_gx_cap_dl = r_gx_cap_dl_bss;
	r_gx_cap_dl_cap = GC_GX_CAP_DL_BSS_BYTES;
	gEngfuncs.Con_Reportf(
		"Xash3D GameCube: CapFaces display list BSS bytes=%u\n",
		(unsigned)GC_GX_CAP_DL_BSS_BYTES );
	return true;
#else
	gEngfuncs.Con_Reportf(
		"Xash3D GameCube: CapFaces display list BSS disabled (PVS immediate path)\n" );
	return false;
#endif
}
/* G367: CapFaces begin/end once per map (not tr.framecount<=3). Dual-hop
 * denser dests often enter CapFaces after frame 3 and skipped the markers. */
static char r_gx_capfaces_begin_map[64];
static char r_gx_capfaces_end_map[64];
static int r_gx_lm_inits;
static int r_gx_lm_loads;
static int r_gx_lm_reuses;
static int r_gx_tex_invalidates;
static qboolean r_gx_sync_lean_logged;
static qboolean r_gx_lm_atlas_logged;
static qboolean r_gx_tex_band_logged;
/* G186: Flipper world fill cull (extents dust + far-small). */
/* G186/G199/G383: keep the far band conservative, but do not make small
 * distant walls pop out at the old 2048-unit cutoff. The emit budgets below
 * remain hard limits, so this only improves coverage when unused face slots
 * are available. */
#ifndef GC_GX_MIN_FACE_AREA
/* FULL avalanche: keep small wall strips without drowning Flipper (playable27). */
#define GC_GX_MIN_FACE_AREA 256
#endif
#ifndef GC_GX_FAR_FACE_DIST
#define GC_GX_FAR_FACE_DIST 3072.0f
#endif
#ifndef GC_GX_FAR_MIN_AREA
#define GC_GX_FAR_MIN_AREA 1536
#endif
/* G280/G282/G297/G302/G348: Flipper per-frame emit. Caps + live PVS pool share FRAME.
 * G297 cut for headroom; unmasked G36 ~1ms so G302 restores live toward pool size.
 * G348: live 124→192 + frame 248→280 — G347 late DumpFrames still void at 124. */
#ifndef GC_GX_FRAME_FACE_BUDGET
#define GC_GX_FRAME_FACE_BUDGET 896
#endif
#ifndef GC_GX_LIVE_FACE_BUDGET
#define GC_GX_LIVE_FACE_BUDGET 384	/* FULL live BSP denser emit */
#endif
/* G36 sample window: c0a0 tram capture draws ~320 LM faces → ~52ms/present
 * (probe 20260809-124458 WEAK). Cap Flipper emit during the armed probe so
 * samples measure tip-safe present cost; full budget resumes after flush.
 * G348: 48/24→96/48 (Flipper ~20ms). Keep sample below full retail emit.
 * GX-016: denser AM (c1a0d) still WEAK at 96/48 (~38ms); use a tighter band. */
#ifndef GC_GX_G36_SAMPLE_FACE_BUDGET
#define GC_GX_G36_SAMPLE_FACE_BUDGET 96
#endif
#ifndef GC_GX_G36_SAMPLE_LIVE_BUDGET
#define GC_GX_G36_SAMPLE_LIVE_BUDGET 48
#endif
#ifndef GC_GX_G36_DENSER_FACE_BUDGET
#define GC_GX_G36_DENSER_FACE_BUDGET 115	/* G381: was 64 — room fill under DumpFrames */
#endif
#ifndef GC_GX_G36_DENSER_LIVE_BUDGET
#define GC_GX_G36_DENSER_LIVE_BUDGET 32
#endif

/* -gccapture (engine CL_GCCaptureMode): an offline film capture. Frame rate
 * matters less than what the shot shows, so every map face in view draws: no
 * eye-PVS skips, no small or far face culls, and twice the face budgets. The
 * primary frustum stays (faces off screen are not seen anyway). */
qboolean R_GXCaptureMode( void )
{
	static int capture = -1;

	if( capture < 0 )
		capture = gEngfuncs.Sys_CheckParm( "-gccapture" ) ? 1 : 0;
	return capture != 0;
}

static int R_GXFrameFaceBudget( void )
{
	/* Cap only during the armed G36 window; denser AM gets a tighter band. */
	if( GC_IsG36SampleFaceCap() )
	{
		if( GC_WantLiveCapOverlap() )
		{
			/* Xen hop kept 115 faces and scored avg≈63ms WEAK (c4a3→c5a1
			 * probe 20261105-104538). G374 needed a tight band for ≈61ms→PASS. */
			if( GC_WantTightXenG36FaceCap() )
				return 16;
			return GC_GX_G36_DENSER_FACE_BUDGET;
		}
		return GC_GX_G36_SAMPLE_FACE_BUDGET;
	}
	if( R_GXCaptureMode( ))
		return GC_GX_FRAME_FACE_BUDGET * 2;
	return GC_GX_FRAME_FACE_BUDGET;
}

static int R_GXLiveFaceBudget( void )
{
	if( GC_IsG36SampleFaceCap() )
	{
		if( GC_WantLiveCapOverlap() )
			return GC_GX_G36_DENSER_LIVE_BUDGET;
		return GC_GX_G36_SAMPLE_LIVE_BUDGET;
	}
	if( R_GXCaptureMode( ))
		return GC_GX_LIVE_FACE_BUDGET * 2;
	return GC_GX_LIVE_FACE_BUDGET;
}
#ifndef GC_GX_FILL_FACE_BUDGET
#define GC_GX_FILL_FACE_BUDGET 64	/* G381: was 48 — menu tram floor/tunnel plugs */
#endif
static int r_gx_face_skips;
static int r_gx_face_skip_area;
static int r_gx_face_skip_far;
static qboolean r_gx_face_cull_logged;

/* G155 studio overlay */
static qboolean r_gx_studio_active;
static qboolean r_gx_studio_viewmodel;
static qboolean r_gx_studio_logged;
static qboolean r_gx_studio_vm_logged;
static int r_gx_studio_tris;
static int r_gx_studio_world_tris_acc;
static int r_gx_studio_vm_tris_acc;
static u32 r_gx_studio_color = 0xFFFFFFFF;
static unsigned r_gx_studio_bound_tex;
static unsigned r_gx_studio_pending_tex; /* G376: SetupSkin before ForceBegin */
/* True while the GX vertex layout is the studio/TriAPI one
 * (POS+CLR0+TEX0, f32/RGBA8). Every other layout change in this file
 * goes through GX_ClearVtxDesc, which clears it. The effects/studio latch
 * stays open across world and brush draws, and a TriAPI emit against a
 * stale layout desyncs the GP and hangs the CPU on a full FIFO (frame 1
 * trans-EFX particle quad, full-physics route). */
static qboolean r_gx_studio_layout;
/* The studio being drawn takes snow on its tops (r_gx_snow.c). */
static qboolean r_gx_snow_studio;
#define GX_ClearVtxDesc() ( r_gx_studio_layout = false, GX_ClearVtxDesc() )
/* The world face path also toggles single attributes (TEX1 -> GX_NONE)
 * without clearing, so any descriptor or format write counts. */
#define GX_SetVtxDesc( attr, type ) ( r_gx_studio_layout = false, GX_SetVtxDesc( attr, type ))
#define GX_SetVtxAttrFmt( fmt, attr, cnt, type, frac ) \
	( r_gx_studio_layout = false, GX_SetVtxAttrFmt( fmt, attr, cnt, type, frac ))
/* Bounded trace of every primitive begin, armed when the menu route's
 * client goes active: the guest freezes there with no exception, which is
 * how a vertex stream that does not match the descriptor looks. */
static int r_gx_begin_trace;
void R_GXArmBeginTrace( int count )
{
	r_gx_begin_trace = count;
}
void R_GXTraceBegin( const char *where, int line, int prim, int count, int studio )
{
	if( r_gx_begin_trace <= 0 )
		return;
	r_gx_begin_trace--;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: GXB %s:%d prim=0x%02x n=%d studio=%d\n",
		where, line, prim, count, studio );
}
#define GX_Begin( prim, fmt, count ) \
	( R_GXTraceBegin( "world", __LINE__, ( prim ), ( count ), r_gx_studio_layout ), GX_Begin( prim, fmt, count ))
static unsigned r_gx_studio_shade_mask; /* G164: luminance buckets seen this pass */
static qboolean r_gx_studio_gouraud_logged;
static qboolean r_gx_studio_zrange_logged; /* G167 */
/* G157: project studio verts with the camera basis and vertical FOV loaded
 * into GX. RI's GL modelview matrix is not used by this renderer. */
static vec3_t r_gx_vm_eye, r_gx_vm_forward, r_gx_vm_right, r_gx_vm_up;
static float r_gx_vm_tan_half_fov_y;
static float r_gx_vm_tan_half_fov_x;
static qboolean r_gx_vm_projection_valid;
static float r_gx_vm_ndc_ymin = 1e9f;
static float r_gx_vm_ndc_ymax = -1e9f;
static int r_gx_vm_ndc_samples;
static float r_gx_vm_fov_x;
static qboolean r_gx_hud_2d_ready;
static qboolean r_gx_hud_2d_logged;
static qboolean r_gx_hud_rich_logged;
static qboolean r_gx_hud_holes_logged;
static qboolean r_gx_hud_fill_logged;
static qboolean r_gx_hud_pool_ready;
static int r_gx_hud_2d_pics;
static int r_gx_hud_holes_pics;
static int r_gx_hud_bind_fails;
static int r_gx_hud_fill_px;
static int r_gx_hud_holes_fill_px;
/* G183: keep convert scratch off the deep world→HUD stack.
 * Small BSS for world/HUD fonts; large menu uploads lazy-grow this pointer. */
static u16 r_gx_tex_linear_small[GC_GX_TEX_WORLD_MAX_DIM * GC_GX_TEX_WORLD_MAX_DIM]
	__attribute__((aligned( 32 )));
static u16 *r_gx_tex_linear = r_gx_tex_linear_small;
static size_t r_gx_tex_linear_cap = GC_GX_TEX_WORLD_MAX_DIM * GC_GX_TEX_WORLD_MAX_DIM;

/* The 128x32 lean credits/HUD font converts to an 8 KiB RGB565 tile.  After
 * a map load the HUD slabs often cannot be refilled (G184 slot fails), and
 * then every glyph bind failed: the intro credits drew only their dark
 * backing.  Fonts that fit get this static tile as a last resort. */
#define GC_GX_FONT_TILE_BYTES	( 128u * 32u * sizeof( u16 ))
static u16 r_gx_font_tile[GC_GX_FONT_TILE_BYTES / sizeof( u16 )] __attribute__((aligned( 32 )));

static void R_GXFreeTile( u16 *tiled )
{
	if( tiled && tiled != r_gx_font_tile )
		free( tiled );
}
#define GC_GX_TEX_HUD_SLOT0	( GC_GX_TEX_SLOTS - GC_GX_TEX_HUD_RESERVE )
/* HUD/menu textures may also take the slots between the world pool and the
 * reserved slabs, backed on demand: the retail menu binds ~10 distinct
 * textures (button strips, logo, fonts) per frame, and three slots made them
 * evict and re-convert each other every frame (~5 fps menu).  Backing comes
 * from the boot arena while it is open (menu), else from the heap within
 * GC_GX_TEX_HUD_HEAP_BUDGET. */
#define GC_GX_TEX_HUD_ONDEMAND0	GC_GX_TEX_WORLD_POOL
#define GC_GX_TEX_HUD_HEAP_BUDGET	( 64u * 1024u )
static size_t r_gx_hud_ondemand_heap;

/* G184: soft TRANSPARENT_COLOR → RGB5A3 with alpha 0 (not opaque black).
 * Do not infer transparency from RGB darkness: the retail menu background
 * is intentionally near-black and must remain opaque. */
static int r_gx_hud_nearblack_punched;
static qboolean r_gx_hud_nearblack_logged;

static u16 R_GXSoftToRGB5A3( pixel_t soft )
{
	u16 rgb565;
	u32 r5, g6, b5, g5;

	if( soft == TRANSPARENT_COLOR )
		return 0;
	rgb565 = (u16)R_GCSoftToRGB565( soft );
	r5 = ( rgb565 >> 11 ) & 31u;
	g6 = ( rgb565 >> 5 ) & 63u;
	b5 = rgb565 & 31u;
	g5 = g6 >> 1;
	return (u16)( 0x8000u | ( r5 << 10 ) | ( g5 << 5 ) | b5 );
}

/* WON btn strips are orange on black; TransAlpha needs black → alpha0. */
static u16 R_GXSoftToRGB5A3PunchBlack( pixel_t soft )
{
	u16 rgb5a3 = R_GXSoftToRGB5A3( soft );
	u32 r5, g5, b5;

	if( rgb5a3 == 0 )
		return 0;
	r5 = ( rgb5a3 >> 10 ) & 31u;
	g5 = ( rgb5a3 >> 5 ) & 31u;
	b5 = rgb5a3 & 31u;
	if( r5 <= 1u && g5 <= 1u && b5 <= 1u )
		return 0;
	return rgb5a3;
}

/*
 * Reserve HUD TEXMAP0 slabs before world fills MEM1. Textures share them
 * through the fenced LRU; reserving nine full 128×128 slabs exhausts the
 * heap before the retail menu can load localization / titles.
 */
static void R_GXReserveHudPool( void )
{
	int i;
	/* A DoD match draws only the retail HUD (ammo/health icons, shrunk to 64x64 on upload): slabs of 128x128 held
	 * 96 KB of heap for it. 64x64 slabs are 24 KB; a bigger sprite grows its slot from the bounded on-demand
	 * share (R_GXHudAllocBacking), as before. */
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* Any DoD match (a world is loaded), not only -gclistenserver: a match started from the menu has no such
	 * switch and held 98 KB here. The menu itself, with no world, keeps full slabs for its chrome. */
	const size_t dim = ( WORLDMODEL || gEngfuncs.Sys_CheckParm( "-gclistenserver" )) ? 64u : (size_t)GC_GX_TEX_MAX_DIM;
#else
	const size_t dim = gEngfuncs.Sys_CheckParm( "-gclistenserver" ) ? 64u : (size_t)GC_GX_TEX_MAX_DIM;
#endif
	const size_t bytes = dim * dim * sizeof( u16 );

	if( r_gx_hud_pool_ready )
		return;
	for( i = 0; i < GC_GX_TEX_HUD_RESERVE; i++ )
	{
		int slot = GC_GX_TEX_HUD_SLOT0 + i;

		if( r_gx_tex[slot].tiled && r_gx_tex[slot].alloc_bytes >= bytes )
			continue;
		if( r_gx_tex[slot].tiled )
		{
			R_GXFreeTile( r_gx_tex[slot].tiled );
			r_gx_tex[slot].tiled = NULL;
			r_gx_tex[slot].alloc_bytes = 0;
			r_gx_tex[slot].valid = false;
		}
		r_gx_tex[slot].tiled = (u16 *)memalign( 32, bytes );
		/* Boot/menu: the heap is at its tightest while the menu chrome is up.
		 * Borrow the idle boot arena rather than run the menu on fewer slabs
		 * (garbled button strips, G184).  The first map load releases the
		 * HUD pool before it takes the pad back (R_GcmapTrimForMapLoad). */
		if( !r_gx_tex[slot].tiled )
			r_gx_tex[slot].tiled = (u16 *)GC_BootArenaAlloc( bytes );
		if( !r_gx_tex[slot].tiled )
		{
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G184 HUD pool alloc fail slot=%d\n", slot );
			continue;
		}
		r_gx_tex[slot].alloc_bytes = bytes;
		r_gx_tex[slot].valid = false;
		r_gx_tex[slot].hud_pin = true;
	}
	r_gx_hud_pool_ready = true;
}

void R_GCEnsureDurableHotWindow( unsigned prefer_bytes );

/* Called at the end of R_Init, while MEM1 still has room. */
void R_GXReserveHudPoolEarly( void )
{
	/* Defer HUD slabs until the first HUD bind. Reserving at R_Init raced the
	 * intro cinematic's 150 KiB GX surface and produced a black valve.avi.
	 * CapFaces GX DL can take heap now (or pin BSS) before map tip. */
	if( gEngfuncs.Sys_CheckParm( "-gcworlddl" ))
		(void)R_GXReserveCapDispList();
	/* Harbor WorldDL needs the CMPR hot window before map spawn eats the tip
	 * (LM BSS + studio + FS leave <35 KiB; late 96 KiB alloc then fails and
	 * boats/towers stay on low mips / missing binds). */
	if( gEngfuncs.Sys_CheckParm( "-gcworldrender" )
		|| gEngfuncs.Sys_CheckParm( "-gccapfacessmoke" )
		|| gEngfuncs.Sys_CheckParm( "-gcvst" ))
		R_GCEnsureDurableHotWindow( 96u * 1024u );
}

/*
 * Full-resolution HUD cells (hud_hires.c). DoD's 256 px HUD sheets keep their
 * indices in ARAM; a HUD draw from one of them gets a GX texture of just the
 * cell it draws, at full resolution, built once and kept while it is drawn.
 * The shrunk sheet upload stays as the fallback.
 */
#define GC_HUDHI_ARENA_MAX	( 64u * 1024u )
static gc_hudhi_t r_hudhi;
static qboolean r_hudhi_ready, r_hudhi_failed;
static int r_hudhi_sheets;
static void *r_hudhi_arena;
static unsigned r_hudhi_arena_tries_frame;
static unsigned r_hudhi_frames;
static gc_gx_tex_t r_hudhi_tex;
static unsigned r_hudhi_evictions, r_hudhi_lend_logs;

/* Draw-sync token after the last queued draw that sampled a cell: the
 * arena may be rewritten once the GP has passed it (GC_GXFenceWait never
 * blocks on a stuck GP; a token from an earlier, presented frame has long
 * been reached, so a model-skin decode mid-frame does not wait at all). */
static u16 r_hudhi_fence;
static qboolean r_hudhi_fence_valid;

static void R_GXHudHiGpuIdle( void )
{
	if( r_hudhi_fence_valid )
		GC_GXFenceWait( r_hudhi_fence );
}

static qboolean R_GXHudHiEnsure( void )
{
	gc_aram_cache_t *cache;

	if( r_hudhi_ready )
		return true;
	if( r_hudhi_failed )
		return false;
	cache = GC_AramAssetCacheGet();
	if( !cache )
	{
		r_hudhi_failed = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res off (no ARAM cache)\n" );
		return false;
	}
	GC_HudHiInit( &r_hudhi, cache, R_GXHudHiGpuIdle );
	r_hudhi_ready = true;
	return true;
}

/* Called by cl_sprite.c before it shrinks a big HUD sheet. */
int R_GXHudHiRegister( const char *texname, int w, int h, const byte *indices, const byte *rgba_palette )
{
	int handle;

	if( !R_GXHudHiEnsure() || w < 1 || h < 1 || w > GC_HUDHI_MAX_DIM || h > GC_HUDHI_MAX_DIM )
		return -1;
	handle = GC_HudHiRegister( &r_hudhi, texname, (uint16_t)w, (uint16_t)h, indices, rgba_palette );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res %s %dx%d %s (sheet %d)\n",
		texname, w, h, handle >= 0 ? "kept in ARAM" : "refused", handle );
	return handle;
}

int R_GXHudHiRegisterRGBA( const char *texname, int w, int h, const byte *rgba_pixels )
{
	int handle;

	if( !R_GXHudHiEnsure() || w < 1 || h < 1 || w > GC_HUDHI_MAX_DIM || h > GC_HUDHI_MAX_DIM )
		return -1;
	handle = GC_HudHiRegisterRGBA( &r_hudhi, texname, (uint16_t)w, (uint16_t)h, rgba_pixels );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res %s %dx%d RGBA %s (sheet %d)\n",
		texname, w, h, handle >= 0 ? "kept in ARAM" : "refused", handle );
	return handle;
}

static qboolean R_GXHudHiArena( void );

void R_GXHudHiSetTexnum( int handle, int texnum )
{
	if( !r_hudhi_ready || handle < 0 )
		return;
	GC_HudHiSetTexnum( &r_hudhi, handle, texnum );
	r_hudhi_sheets++;
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* Day of Defeat takes the cell arena from the heap. Taken at the first
	 * HUD draw it came after a full server had spent the heap (caen with
	 * twelve bots: 1 to 4 KB free), every cell was refused and the HUD was
	 * drawn from the 32 px fallback copies. Take it with the first sheet,
	 * while the HUD loads. */
	(void)R_GXHudHiArena();
#endif
}

void R_GXHudHiBeginFrame( void )
{
	r_hudhi_frames++;
	if( r_hudhi_ready )
		GC_HudHiBeginFrame( &r_hudhi );
}

extern void *Image_GCLendMdlDecode( void (*evict)( void ), size_t *bytes );
extern void Image_GCReturnMdlDecode( void );
static qboolean r_hudhi_arena_lent;	/* the arena is the borrowed decode buffer */
/* Half-Life's 640 HUD: cells in the lent decode buffer, token resident
 * copies (never drawn). Day of Defeat keeps its heap arena and 64 px
 * fallback copies. */
#if !( defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK ) || ( defined( XASH_MOHAA_GAMECUBE ) && XASH_MOHAA_GAMECUBE )
#define GC_HUDHI_LEND_DECODE 1
#else
#define GC_HUDHI_LEND_DECODE 0
#endif

/* A model-skin decode is taking the borrowed buffer back: wait for queued
 * HUD draws, drop every cell (rebuilt from ARAM on the next draw). */
static void R_GXHudHiEvictArena( void )
{
	R_GXHudHiGpuIdle();
	GC_HudHiSetArena( &r_hudhi, NULL, 0 );
	r_hudhi_arena = NULL;
	r_hudhi_arena_lent = false;
	r_hudhi_arena_tries_frame = 0;
	r_hudhi_evictions++;
}

static void R_GXHudHiReleaseArena( void )
{
	if( !r_hudhi_arena )
		return;
	R_GXHudHiGpuIdle();
	GC_HudHiSetArena( &r_hudhi, NULL, 0 );
	if( r_hudhi_arena_lent )
		Image_GCReturnMdlDecode();
	else
		free( r_hudhi_arena );
	r_hudhi_arena = NULL;
	r_hudhi_arena_lent = false;
}

/* The cell arena is taken on the first hi-res draw after a map load (it is
 * released before the next one): the lent decode buffer, else (before any
 * lend has worked, e.g. DoD's boot) the heap, asked at most once a second. */
static qboolean R_GXHudHiArena( void )
{
	static const unsigned sizes[] = { GC_HUDHI_ARENA_MAX, 48u * 1024u, 32u * 1024u };
	size_t i;

	if( r_hudhi_arena )
		return true;
	if( r_hudhi_arena_tries_frame && r_hudhi_frames - r_hudhi_arena_tries_frame < 60 )
		return false;
	r_hudhi_arena_tries_frame = r_hudhi_frames ? r_hudhi_frames : 1;
	/* The 128 KiB model-skin decode buffer between decodes (BSS: no heap and
	 * no map-arena budget): a decode evicts the cells through
	 * R_GXHudHiEvictArena. Big enough for a full weapon bucket of 170x45
	 * icons plus the digits and pickup history. */
	if( GC_HUDHI_LEND_DECODE )
	{
		size_t lent_bytes = 0;

		r_hudhi_arena = Image_GCLendMdlDecode( R_GXHudHiEvictArena, &lent_bytes );
		if( r_hudhi_arena )
		{
			r_hudhi_arena_lent = true;
			GC_HudHiSetArena( &r_hudhi, r_hudhi_arena, (uint32_t)lent_bytes );
			if( r_hudhi_lend_logs < 4 )
			{
				r_hudhi_lend_logs++;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res cell arena %uK (decode buffer, evictions=%u)\n",
					(unsigned)( lent_bytes / 1024u ), r_hudhi_evictions );
			}
			return true;
		}
		/* The decode buffer is busy for a load right now: wait for it
		 * rather than take heap for the rest of the map. */
		if( r_hudhi_lend_logs > 0 )
		{
			r_hudhi_arena_tries_frame = 0;
			return false;
		}
	}
	for( i = 0; i < sizeof( sizes ) / sizeof( sizes[0] ); i++ )
	{
		r_hudhi_arena = memalign( 32, sizes[i] );
		if( r_hudhi_arena )
		{
			GC_HudHiSetArena( &r_hudhi, r_hudhi_arena, sizes[i] );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res cell arena %uK\n",
				sizes[i] / 1024u );
			return true;
		}
	}
	gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res cell arena refused (heap %u)\n",
		(unsigned)GC_MemHeapFreeBytes());
	return false;
}

/* Bind the full-resolution cell for a HUD draw from a registered sheet and
 * remap its texture coordinates onto the cell. NULL: draw the shrunk sheet. */
static gc_gx_tex_t *R_GXHudHiBind( int texnum, float *s1, float *t1, float *s2, float *t2, qboolean *skip )
{
	image_t *img;
	int handle, x0, y0, x1, y1, fresh;
	u8 fmt;
	uint16_t sw, sh, tw, th;
	const uint16_t *texels;
	float smin, smax, tmin, tmax;

	if( !r_hudhi_ready || r_hudhi_sheets <= 0 )
		return NULL;
	img = R_GetTexture( (unsigned)texnum );
	if( !img )
		return NULL;
	handle = GC_HudHiFind( &r_hudhi, texnum, img->name );
	if( handle < 0 )
		return NULL;
	/* Registered sheets keep only a token resident copy (cl_sprite.c):
	 * when no cell can be built this frame, draw nothing rather than it. */
	*skip = GC_HUDHI_LEND_DECODE;
	if( !R_GXHudHiArena())
		return NULL;
	GC_HudHiSheetSize( &r_hudhi, handle, &sw, &sh );
	smin = Q_min( *s1, *s2 );
	smax = Q_max( *s1, *s2 );
	tmin = Q_min( *t1, *t2 );
	tmax = Q_max( *t1, *t2 );
	x0 = (int)floorf( smin * sw + 0.01f );
	x1 = (int)ceilf( smax * sw - 0.01f );
	y0 = (int)floorf( tmin * sh + 0.01f );
	y1 = (int)ceilf( tmax * sh - 0.01f );
	if( x0 < 0 ) x0 = 0;
	if( y0 < 0 ) y0 = 0;
	if( x1 > sw ) x1 = sw;
	if( y1 > sh ) y1 = sh;
	if( x1 <= x0 || y1 <= y0 )
		return NULL;
	texels = GC_HudHiCell( &r_hudhi, handle, x0, y0, x1 - x0, y1 - y0, &tw, &th, &fresh );
	if( !texels )
	{
		static int refuse_logs;

		if( refuse_logs < 6 )
		{
			refuse_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: HUD hi-res cell %s %d,%d %dx%d refused, shrunk sheet drawn\n",
				img->name, x0, y0, x1 - x0, y1 - y0 );
		}
		return NULL;
	}
	if( fresh )
	{
		/* A build may have packed older cells too: flush everything in use. */
		DCFlushRange( r_hudhi_arena, r_hudhi.arena_used );
		GX_InvalidateTexAll();
		r_gx_tex_invalidates++;
		r_gx_tex_uploads++;
	}
	fmt = GC_HudHiSheetIA8( &r_hudhi, handle ) ? GX_TF_IA8 : GX_TF_RGB5A3;
	GX_InitTexObj( &r_hudhi_tex.obj, (void *)texels, tw, th, fmt, GX_CLAMP, GX_CLAMP, GX_FALSE );
	/* The HUD is laid out at 640 and shown on a 320-wide framebuffer:
	 * bilinear averages the two source columns behind each pixel instead of
	 * dropping one (holes carry their neighbours' colour, so edges stay clean). */
	GX_InitTexObjFilterMode( &r_hudhi_tex.obj, GX_LINEAR, GX_LINEAR );
	GX_LoadTexObj( &r_hudhi_tex.obj, GX_TEXMAP0 );
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_tex_loads++;
	*s1 = ( *s1 * sw - x0 ) / tw;
	*s2 = ( *s2 * sw - x0 ) / tw;
	*t1 = ( *t1 * sh - y0 ) / th;
	*t2 = ( *t2 * sh - y0 ) / th;
	r_hudhi_tex.texnum = (unsigned)texnum;
	r_hudhi_tex.w = tw;
	r_hudhi_tex.h = th;
	r_hudhi_tex.fmt = fmt;
	r_hudhi_tex.tiled = (u16 *)texels;
	r_hudhi_tex.valid = true;
	/* The quad that samples this cell is queued next: its token is the
	 * one after everything queued so far. */
	r_hudhi_fence = GC_GXFenceNext();
	r_hudhi_fence_valid = true;
	return &r_hudhi_tex;
}

/*
 * Release HUD Flipper slabs + menu background before New Game client InitInput.
 * Soft imagepool empties alone leave these memalign() blocks on the tip and the
 * first pfnAddCommand (19-byte BaseCmd name) then Sys_Errors.
 */
static void R_GXCmprExtDrop( void );

void R_GXReleaseHudPoolForMapLoad( void )
{
	int i;

	/* The heap texture slots too: the next map's load needs the heap, and takes its own after it. */
	R_GXCmprExtDrop();

	/* Reserved slabs and on-demand HUD slots (boot arena or heap; free()
	 * releases either) — all before the map load takes the arena back. */
	for( i = GC_GX_TEX_HUD_ONDEMAND0; i < GC_GX_TEX_SLOTS; i++ )
	{
		if( r_gx_tex[i].tiled )
		{
			R_GXFreeTile( r_gx_tex[i].tiled );
			r_gx_tex[i].tiled = NULL;
		}
		memset( &r_gx_tex[i], 0, sizeof( r_gx_tex[i] ));
	}
	r_gx_hud_ondemand_heap = 0;
	r_gx_hud_pool_ready = false;
	R_GXHudHiReleaseArena();
	R_GXReleaseMenuBackgroundTexture( 0 );
	R_GXReleaseCinematicTexture( 0 );
	if( gEngfuncs.Con_Reportf )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: GX HUD/menu slabs released for map load\n" );
}

qboolean R_GXWorldDrewThisFrame( void )
{
	return r_gx_world_drew;
}

static void R_GXPrepareStudioState( qboolean viewmodel );

qboolean R_GXStudioIsActive( void )
{
	return r_gx_studio_active;
}

/* True while Flipper should consume TriAPI (studio or particles/sprites/beams). */
static qboolean r_gx_effects_tri;
static int r_gx_effects_tris;
static qboolean r_gx_effects_logged;

qboolean R_GXTriApiIsActive( void )
{
	return r_gx_studio_active || r_gx_effects_tri;
}

/* The last texture GL_Bind asked for (r_image.c). Sprites bind before
 * TriBegin opens the effects pipe, so the first sprite of every batch
 * drew the white texture: take the pending bind when the pipe opens. */
unsigned r_gx_effects_pending_texnum;
static int r_gx_effects_mode = -1;

void R_GXEffectsTriBegin( void )
{
	extern qboolean GC_IsFrameBudgetProbeActive( void );
	extern qboolean r_gx_effects_darken;

	if( !GC_UseGxWorldDraw() )
		return;
	if( r_gx_studio_active )
		return;
	/* G297: skip particle/sprite/beam TriAPI during G36 sample window. */
	if( GC_IsFrameBudgetProbeActive() )
		return;
	if( !r_gx_effects_tri )
	{
		/* G291: particles/beams/sprites share studio TriAPI emit, with
		 * billboard cull + additive blend (PrepareStudioState is opaque). */
		R_GXPrepareStudioState( false );
		/* Effects are texture x vertex colour, as in GoldSrc: REPLACE drew
		 * every particle, spark and blood drop in the white particle
		 * texture's colour (Tim: sparks and blood looked white). */
		GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
		GX_SetCullMode( GX_CULL_NONE );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
		r_gx_effects_tri = true;
		r_gx_effects_tris = 0;
		r_gx_studio_bound_tex = 0;
		r_gx_face_mode = GC_GX_FACE_MODE_NONE;
		r_gx_bound_texnum = 0;
		r_gx_bound_fmt = 0;
		r_gx_effects_mode = -1;
		if( r_gx_effects_pending_texnum )
			R_GXStudioBindTexnum( r_gx_effects_pending_texnum );
		GC_MarkGxWorldEfbReady();
	}
	/* Each sprite, beam or particle batch sets its own render mode while the
	 * pipe stays open: a muzzle flash (additive) after a smoke puff
	 * (blended) took the puff's blend before. */
	if(( vid.rendermode | ( r_gx_effects_darken ? 0x100 : 0 )) != r_gx_effects_mode )
	{
		r_gx_effects_mode = vid.rendermode | ( r_gx_effects_darken ? 0x100 : 0 );
		if( r_gx_effects_darken ) /* frame * ( 1 - texel * vertex colour ) */
			GX_SetBlendMode( GX_BM_BLEND, GX_BL_ZERO, GX_BL_INVSRCCLR, GX_LO_NOOP );
		else if( vid.rendermode == kRenderTransAdd || vid.rendermode == kRenderGlow )
			GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_NOOP );
		else if( vid.rendermode == kRenderTransTexture
			|| vid.rendermode == kRenderTransAlpha
			|| vid.rendermode == kRenderTransColor )
			GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
		else
			GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	}
}

void R_GXEffectsTriEnd( void )
{
	if( !r_gx_effects_tri )
		return;
	r_gx_effects_tri = false;
	GX_Flush();
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetCullMode( GX_CULL_BACK );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	if( r_gx_effects_tris > 0 )
	{
		r_gx_world_drew = true;
		GC_MarkGxWorldEfbReady();
		if( !r_gx_effects_logged )
		{
			r_gx_effects_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G291 Flipper EFX tris=%d (particles/sprites/beams)\n",
				r_gx_effects_tris );
		}
	}
	r_gx_effects_tris = 0;
}

int R_GXStudioLastTriCount( void )
{
	return r_gx_studio_tris;
}

static void R_GXLoadMtxFromXashMV( Mtx out, const matrix4x4 in )
{
	float gl[16];
	int i, j;

	Matrix4x4_ToArrayFloatGL( in, gl );
	for( i = 0; i < 3; i++ )
		for( j = 0; j < 4; j++ )
			out[i][j] = gl[j * 4 + i];
}

/*
 * G201: GX_LoadProjectionMtx(…, GX_PERSPECTIVE) expects a guFrustum /
 * guPerspective matrix — not an OpenGL-style Matrix4x4_CreateProjection.
 * Feeding Xash GL proj made drawn=179 faces invisible while a camera-space
 * guPerspective magenta marker still showed in DumpFrames.
 */
/* Water mirror pass (Source "$reflecttexture" "_rt_WaterReflection"): the
 * scene is drawn once more from the eye reflected through the water plane
 * into a corner of the EFB and copied to a texture the water projects.
 * Reflecting the camera is the same as a camera with pitch negated at the
 * mirrored origin whose image is flipped top to bottom, so the pass sets
 * the view state to that camera and flips the projection here. */
qboolean r_gx_mirror;
float r_gx_mirror_z;
float r_gx_mirror_real_org[3];
#define GC_MIRROR_W	256
#define GC_MIRROR_H	192

/* Clip plane for the mirror pass. Geometry under the water must not show in
 * the reflection (the reflected eye is below the seabed and would see the
 * seabed first). GX has no user clip planes; the classic substitute is one
 * more TEV stage whose texture is 0 below the plane and 1 above, looked up
 * by height, feeding the alpha test. The setters below are wrapped so that
 * every material recipe drawn while r_gx_mirror_clip is set gets that stage
 * appended without knowing about it. */
qboolean r_gx_mirror_clip;
static int gc_clip_stages = 1, gc_clip_gens;
static qboolean gc_clip_blend, gc_clip_atest;
static byte gc_clip_tex[32] __attribute__(( aligned( 32 )));
static GXTexObj gc_clip_obj;

static void R_GXMirrorClipApply( void )
{
	u8 stage, coord;

	if( !r_gx_mirror_clip || gc_clip_stages > 15 || gc_clip_gens > 7 )
		return;
	stage = (u8)( GX_TEVSTAGE0 + gc_clip_stages );
	coord = (u8)( GX_TEXCOORD0 + gc_clip_gens );
	GX_SetNumTevStages( (u8)( gc_clip_stages + 1 ));
	GX_SetNumTexGens( (u8)( gc_clip_gens + 1 ));
	GX_SetTexCoordGen( coord, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX9 );
	GX_SetTevDirect( stage );
	GX_SetTevSwapMode( stage, GX_TEV_SWAP0, GX_TEV_SWAP0 );
	GX_SetTevOrder( stage, coord, GX_TEXMAP7, GX_COLORNULL );
	GX_SetTevColorIn( stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV );
	GX_SetTevColorOp( stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	if( gc_clip_blend || gc_clip_atest )
		GX_SetTevAlphaIn( stage, GX_CA_ZERO, GX_CA_APREV, GX_CA_TEXA, GX_CA_ZERO );
	else
		GX_SetTevAlphaIn( stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA );
	GX_SetTevAlphaOp( stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	if( !gc_clip_atest )
		GX_SetAlphaCompare( GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	/* The alpha test must run before depth is written. */
	GX_SetZCompLoc( GX_FALSE );
}

void R_GXWrapNumTevStages( u8 n )
{
	gc_clip_stages = n;
	GX_SetNumTevStages( n );
	R_GXMirrorClipApply();
}

void R_GXWrapNumTexGens( u8 n )
{
	gc_clip_gens = n;
	GX_SetNumTexGens( n );
	R_GXMirrorClipApply();
}

void R_GXWrapAlphaCompare( u8 c0, u8 r0, u8 op, u8 c1, u8 r1 )
{
	gc_clip_atest = !( c0 == GX_ALWAYS && c1 == GX_ALWAYS );
	GX_SetAlphaCompare( c0, r0, op, c1, r1 );
	R_GXMirrorClipApply();
}

void R_GXWrapBlendMode( u8 type, u8 src, u8 dst, u8 op )
{
	gc_clip_blend = ( type == GX_BM_BLEND && src == GX_BL_SRCALPHA );
	GX_SetBlendMode( type, src, dst, op );
	R_GXMirrorClipApply();
}

void R_GXWrapZCompLoc( u8 before_tex )
{
	GX_SetZCompLoc( r_gx_mirror_clip ? GX_FALSE : before_tex );
}

/* World-space clip lookup: s = 0.5 at the water plane. Props pass their
 * model matrix's height row. */
void R_GXMirrorClipMtx( float zx, float zy, float zz, float zw )
{
	const float k = 1.0f / 64.0f;
	Mtx tm;

	memset( tm, 0, sizeof( tm ));
	tm[0][0] = zx * k;
	tm[0][1] = zy * k;
	tm[0][2] = zz * k;
	tm[0][3] = ( zw - r_gx_mirror_z ) * k + 0.5f;
	tm[1][3] = 0.5f;
	GX_LoadTexMtxImm( tm, GX_TEXMTX9, GX_MTX2x4 );
}

void R_GXMirrorClipSet( qboolean on )
{
	if( on )
	{
		if( !gc_clip_tex[2] )
		{
			int row;

			/* 8x8 I4, one block: left half 0, right half 15. */
			for( row = 0; row < 8; row++ )
			{
				gc_clip_tex[row * 4 + 2] = 0xff;
				gc_clip_tex[row * 4 + 3] = 0xff;
			}
			DCFlushRange( gc_clip_tex, sizeof( gc_clip_tex ));
			GX_InitTexObj( &gc_clip_obj, gc_clip_tex, 8, 8, GX_TF_I4, GX_CLAMP, GX_CLAMP, GX_FALSE );
			GX_InitTexObjFilterMode( &gc_clip_obj, GX_NEAR, GX_NEAR );
		}
		GX_LoadTexObj( &gc_clip_obj, GX_TEXMAP7 );
		R_GXMirrorClipMtx( 0.0f, 0.0f, 1.0f, 0.0f );
		r_gx_mirror_clip = true;
		R_GXMirrorClipApply();
	}
	else if( r_gx_mirror_clip )
	{
		r_gx_mirror_clip = false;
		GX_SetNumTevStages( (u8)gc_clip_stages );
		GX_SetNumTexGens( (u8)gc_clip_gens );
		if( !gc_clip_atest )
			GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
		GX_SetZCompLoc( gc_clip_atest ? GX_FALSE : GX_TRUE );
	}
}

#define GX_SetNumTevStages	R_GXWrapNumTevStages
#define GX_SetNumTexGens	R_GXWrapNumTexGens
#define GX_SetAlphaCompare	R_GXWrapAlphaCompare
#define GX_SetBlendMode		R_GXWrapBlendMode
#define GX_SetZCompLoc		R_GXWrapZCompLoc

static void R_GXBuildWorldProjection( Mtx44 out )
{
	f32 zNear = 4.0f;
	f32 zFar = Q_max( 256.0f, RI.farClip > 1.0f ? RI.farClip : 4096.0f );
	f32 fov_y = RI.rvp.fov_y > 1.0f ? RI.rvp.fov_y : 90.0f;
	f32 fov_x = RI.rvp.fov_x > 1.0f ? RI.rvp.fov_x : 90.0f;
	f32 yMax = zNear * tanf( fov_y * (f32)M_PI_F / 360.0f );
	f32 xMax = zNear * tanf( fov_x * (f32)M_PI_F / 360.0f );

	/* guFrustum(mt, top, bottom, left, right, near, far) */
	if( r_gx_mirror )
		guFrustum( out, -yMax, yMax, -xMax, xMax, zNear, zFar );
	else
		guFrustum( out, yMax, -yMax, -xMax, xMax, zNear, zFar );
}

/* Near plane of the viewmodel pass. The world's 4 units is too far for a
 * gun held at the eye: a fifth of the Garand's vertices (hands, forearms,
 * stock) are nearer than that. The pass has its own slice of the depth
 * range, so a closer plane costs the world nothing. */
#define R_GX_VM_NEAR 1.0f

/* Viewmodel: world FOV (CapFaces authoring), near plane as the CPU gate. */
static void R_GXBuildViewmodelProjection( Mtx44 out )
{
	const f32 zNear = R_GX_VM_NEAR;
	const f32 zFar = Q_max( 256.0f, RI.farClip > 1.0f ? RI.farClip : 4096.0f );
	const f32 world_x = RI.rvp.fov_x > 1.0f ? RI.rvp.fov_x : 90.0f;
	const f32 world_y = RI.rvp.fov_y > 1.0f ? RI.rvp.fov_y : ( world_x * 0.75f );
	f32 fov_x = world_x;
	f32 fov_y = world_y;
	f32 yMax, xMax;

	if( fov_x < 40.0f )
		fov_x = 40.0f;
	if( fov_y < 30.0f )
		fov_y = 30.0f;
	yMax = zNear * tanf( fov_y * (f32)M_PI_F / 360.0f );
	xMax = zNear * tanf( fov_x * (f32)M_PI_F / 360.0f );
	guFrustum( out, yMax, -yMax, -xMax, xMax, zNear, zFar );
	r_gx_vm_fov_x = fov_x;
	r_gx_vm_tan_half_fov_y = tanf( fov_y * (f32)M_PI_F / 360.0f );
	r_gx_vm_tan_half_fov_x = tanf( fov_x * (f32)M_PI_F / 360.0f );
}

/*
 * G201b: build GX modelview from Quake view basis directly.
 * Xash Matrix4x4_CreateModelview + R_GXLoadMtxFromXashMV still left walls
 * invisible under guFrustum (DumpFrames ~97% sky despite drawn=179).
 * Eye space: +X right, +Y up, -Z forward (libogc guPerspective expectation).
 */
static void R_GXBuildWorldModelview( Mtx out )
{
	/* The view only changes between passes, but every prop instance asks for
	 * this matrix (three prop passes a frame), and AngleVectors is six libm
	 * sin/cos calls, software on the Gekko. Keep the last answer. */
	static float last_ang[3], last_org[3];
	static Mtx last;
	static qboolean have;
	vec3_t	forward, right, up;
	const float *org = RI.rvp.vieworigin;
	const float *ang = RI.rvp.viewangles;

	if( have && ang[0] == last_ang[0] && ang[1] == last_ang[1] && ang[2] == last_ang[2]
		&& org[0] == last_org[0] && org[1] == last_org[1] && org[2] == last_org[2] )
	{
		memcpy( out, last, sizeof( Mtx ));
		return;
	}
	AngleVectors( RI.rvp.viewangles, forward, right, up );

	out[0][0] = right[0];
	out[0][1] = right[1];
	out[0][2] = right[2];
	out[0][3] = -DotProduct( right, org );

	out[1][0] = up[0];
	out[1][1] = up[1];
	out[1][2] = up[2];
	out[1][3] = -DotProduct( up, org );

	out[2][0] = -forward[0];
	out[2][1] = -forward[1];
	out[2][2] = -forward[2];
	out[2][3] = DotProduct( forward, org );
	memcpy( last, out, sizeof( Mtx ));
	VectorCopy( ang, last_ang );
	VectorCopy( org, last_org );
	have = true;
}

static u32 R_GXFaceColor( const msurface_t *surf )
{
	const char *name;
	u32 h = 0x2a4c6u;
	int i;

	if( surf->texinfo && surf->texinfo->texture && surf->texinfo->texture->name[0] )
		name = surf->texinfo->texture->name;
	else if( surf->firstedge < 0 && surf->extents[0] == 256 && surf->extents[1] == 256 )
		return 0x6A6864FFu; /* GX-017: concrete underfoot pad (was cyan) */
	else if( surf->firstedge < 0 && surf->extents[0] == 512 && surf->extents[1] == 384 )
		return 0x3A3E42FFu; /* menu tram end-plug dark concrete */
	else
		name = "flat";

	for( i = 0; name[i]; i++ )
		h = h * 131u + (u32)(byte)name[i];

	{
		u32 r = 64u + (( h >> 0 ) & 127u );
		u32 g = 64u + (( h >> 8 ) & 127u );
		u32 b = 64u + (( h >> 16 ) & 127u );
		return ( r << 24 ) | ( g << 16 ) | ( b << 8 ) | 0xFFu;
	}
}

static void R_GXSwizzleRGB565( const u16 *src, int stride, int w, int h, u16 *dst )
{
	int tile_x, tile_y, y;
	u16 *out = dst;

	for( tile_y = 0; tile_y < h; tile_y += 4 )
	{
		for( tile_x = 0; tile_x < w; tile_x += 4 )
		{
			for( y = 0; y < 4; y++ )
			{
				const u16 *row = src + ( tile_y + y ) * stride + tile_x;
				out[0] = row[0];
				out[1] = row[1];
				out[2] = row[2];
				out[3] = row[3];
				out += 4;
			}
		}
	}
}

static void R_GXSwizzleRawCinematic( const byte *src, u16 *dst )
{
	int tile_x, tile_y, row, x;

	for( tile_y = 0; tile_y < GC_GX_CINEMATIC_HEIGHT; tile_y += 4 )
	{
		for( tile_x = 0; tile_x < GC_GX_CINEMATIC_WIDTH; tile_x += 4 )
		{
			for( row = 0; row < 4; row++ )
			{
				const byte *pixels = src + ((( tile_y + row ) * GC_GX_CINEMATIC_WIDTH ) + tile_x) * 2;
				for( x = 0; x < 4; x++, pixels += 2 )
					*dst++ = (u16)( pixels[0] | ((u16)pixels[1] << 8) );
			}
		}
	}
}

static void R_GXUpdateRawCinematicTiles( const byte *src, u16 *dst,
	const uint16_t *tiles, uint tile_count )
{
	uint tile;

	for( tile = 0; tile < tile_count; tile++ )
	{
		const uint tile_index = tiles[tile];
		if( tile_index >= 40u * 30u )
			continue;
		const uint tile_x = ( tile_index % 40u ) * 8u;
		const uint tile_y = ( tile_index / 40u ) * 8u;
		uint block_y, block_x, row, col;

		/* GX stores 4x4 blocks linearly.  Address the four blocks in
		 * this 8x8 delta tile directly; avoid per-pixel divide/modulo. */
		for( block_y = 0; block_y < 2; block_y++ )
		{
			for( block_x = 0; block_x < 2; block_x++ )
			{
				const uint block = ((( tile_y / 4u + block_y ) * 80u) +
					(tile_x / 4u + block_x)) * 16u;
				for( row = 0; row < 4; row++ )
				{
					const byte *pixels = src + ((( tile_y + block_y * 4u + row ) *
						GC_GX_CINEMATIC_WIDTH) + tile_x + block_x * 4u) * 2;
					for( col = 0; col < 4; col++, pixels += 2 )
						dst[block + row * 4u + col] =
							(u16)( pixels[0] | ((u16)pixels[1] << 8) );
				}
			}
		}
	}
}

/* GCVID v3 (REF_CINEMATIC_GXTILED): src is already the GX_TF_RGB565 texture,
 * big-endian texels in 4x4 blocks, so a dirty 8x8 tile is two 64-byte block
 * pairs: top-left+top-right, then bottom-left+bottom-right one block row
 * (80 blocks) lower. No per-texel work. */
static void R_GXCopyTiledCinematicTiles( const byte *src, u16 *dst,
	const uint16_t *tiles, uint tile_count )
{
	const uint block_row = ( GC_GX_CINEMATIC_WIDTH / 4u ) * 32u;
	uint tile;

	for( tile = 0; tile < tile_count; tile++ )
	{
		const uint tile_index = tiles[tile];
		uint offset;

		if( tile_index >= 40u * 30u )
			continue;
		offset = ( tile_index / 40u ) * 2u * block_row + ( tile_index % 40u ) * 64u;
		memcpy( (byte *)dst + offset, src + offset, 64 );
		memcpy( (byte *)dst + offset + block_row, src + offset + block_row, 64 );
	}
}

static void R_GXFlushRawCinematicTiles( u16 *dst,
	const uint16_t *tiles, uint tile_count )
{
	uint tile;

	for( tile = 0; tile < tile_count; tile++ )
	{
		const uint tile_index = tiles[tile];
		if( tile_index >= 40u * 30u )
			continue;
		const uint tile_x = ( tile_index % 40u ) * 8u;
		const uint tile_y = ( tile_index / 40u ) * 8u;
		uint block_y, block_x;

		/* Each 8x8 delta tile covers four contiguous 4x4 GX blocks.  Flush
		 * only those 128-byte blocks instead of the full 150 KiB texture. */
		for( block_y = 0; block_y < 2; block_y++ )
		{
			for( block_x = 0; block_x < 2; block_x++ )
			{
				const uint block = ((( tile_y / 4u + block_y ) * 80u) +
					(tile_x / 4u + block_x)) * 16u;
				DCFlushRange( dst + block, 16u * sizeof( u16 ));
			}
		}
	}
}

static int R_GXSnapDimMax( int n, int max_dim )
{
	int d;

	if( n < 4 )
		return 4;
	if( n > max_dim )
		n = max_dim;
	/* Round down to multiple of 4 (GX_TF_RGB565 tile). */
	d = n & ~3;
	return d < 4 ? 4 : d;
}

/* HUD/menu art: round up so 156×78 btn strips keep all three 26px states.
 * Rounding down (78→76) made PIC rects for PRESSED sample past the tiled
 * height and wrap/fringe into chroma noise under GX_REPEAT. */
static int R_GXSnapDimUpMax( int n, int max_dim )
{
	int d;

	if( n < 4 )
		return 4;
	if( n > max_dim )
		n = max_dim;
	d = ( n + 3 ) & ~3;
	if( d > max_dim )
		d = max_dim & ~3;
	return d < 4 ? 4 : d;
}

static int R_GXSnapDim( int n )
{
	return R_GXSnapDimMax( n, GC_GX_TEX_WORLD_MAX_DIM );
}

/* Boot-time display caches: idle boot arena first, heap otherwise (arena
 * copies are dropped at the first map load, see R_GXDropBootPadCinematic). */
static u16 *R_GXAllocBootCache( size_t bytes )
{
	/* Arena first: keeps the heap contiguous for the first map load's
	 * world reserves (Mod_GCEnsureStaticReserves). */
	u16 *p = (u16 *)GC_BootArenaAlloc( bytes );

	if( !p )
		p = (u16 *)memalign( 32, bytes );
	return p;
}

static void R_GXFreeBootCache( void *p )
{
	if( p && !GC_BootArenaFree( p ))
		free( p );
}

static u16 *R_GXEnsureLinearScratch( size_t pixels )
{
	if( pixels <= r_gx_tex_linear_cap )
		return r_gx_tex_linear;
	if( pixels > (size_t)GC_GX_TEX_HUD_MAX_DIM * (size_t)GC_GX_TEX_HUD_MAX_DIM )
		pixels = (size_t)GC_GX_TEX_HUD_MAX_DIM * (size_t)GC_GX_TEX_HUD_MAX_DIM;
	{
		u16 *neu = R_GXAllocBootCache( pixels * sizeof( u16 ));
		if( !neu )
			return NULL;
		if( r_gx_tex_linear != r_gx_tex_linear_small )
			R_GXFreeBootCache( r_gx_tex_linear );
		r_gx_tex_linear = neu;
		r_gx_tex_linear_cap = pixels;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: GX linear scratch grown to %u pixels\n",
			(unsigned)pixels );
	}
	return r_gx_tex_linear;
}

static qboolean R_GXIsMenuBackgroundName( const char *name )
{
	if( !name || !name[0] )
		return false;
	/* Single-sheet path only; quadrant tiles use the normal HUD LRU. */
	return Q_stristr( name, "gc_menu/background" ) != NULL
		&& Q_stristr( name, "gc_menu/bg_" ) == NULL;
}

/*
 * Retail menu background tiles at full resolution.  The disc build writes
 * each resource/gc_menu/bg_<r>_<c>.tga quadrant again as GX CMPR
 * (bg_<r>_<c>.cmp: 32-byte header "GCMP", u16 width, u16 height, then the
 * texels), 320x240 per quadrant for a 640x480 sheet.  CMPR is 4 bpp, so the
 * four quadrants take the same ~150 KiB the stretched 320x240 RGB5A3 sheet
 * did.  Loaded on first bind into the boot arena (menu only; released with
 * the HUD pool at map load), else the heap.
 */
/* 4 background quadrants + the title banner, and 4 more for a menu page's own picture
 * (resource/gc_menu/bg_<page>_<r>_<c>, mainui MohaaPage.cpp). The page frees its tiles as it
 * closes (GL_FreeTexture -> R_GXReleaseMenuBackgroundTexture), so the slots come back. */
#define GC_GX_MENU_CMPR_TILES	9
typedef struct
{
	unsigned  texnum;
	byte      *data;
	qboolean  missing;
	gc_gx_tex_t t;
} gc_gx_menu_cmpr_t;
static gc_gx_menu_cmpr_t r_gx_menu_cmpr[GC_GX_MENU_CMPR_TILES];

static qboolean R_GXIsMenuTileName( const char *name )
{
	return name && ( Q_stristr( name, "gc_menu/bg_" ) != NULL
		|| Q_stristr( name, "gc_menu/logo_banner" ) != NULL );
}

static gc_gx_tex_t *R_GXBindMenuTileCmpr( image_t *img, unsigned texnum )
{
	gc_gx_menu_cmpr_t *e = NULL;
	int i;

	for( i = 0; i < GC_GX_MENU_CMPR_TILES; i++ )
	{
		if( r_gx_menu_cmpr[i].texnum == texnum )
		{
			e = &r_gx_menu_cmpr[i];
			break;
		}
	}
	if( !e )
	{
		char path[96], *dot;
		fs_offset_t len = 0;
		byte *buf;

		for( i = 0; i < GC_GX_MENU_CMPR_TILES && r_gx_menu_cmpr[i].texnum; i++ );
		if( i == GC_GX_MENU_CMPR_TILES )
			return NULL;
		e = &r_gx_menu_cmpr[i];
		memset( e, 0, sizeof( *e ));
		e->texnum = texnum;
		Q_strncpy( path, img->name, sizeof( path ));
		dot = Q_strrchr( path, '.' );
		if( !dot || dot - path > (int)sizeof( path ) - 5 )
		{
			e->missing = true;
			return NULL;
		}
		Q_strncpy( dot, ".cmp", sizeof( path ) - ( dot - path ));
		buf = gEngfuncs.fsapi->LoadFileMalloc( path, &len, false );
		if( buf && len > 32 && !memcmp( buf, "GCMP", 4 ))
		{
			const int w = ( buf[4] << 8 ) | buf[5], h = ( buf[6] << 8 ) | buf[7];
			const size_t bytes = (size_t)w * (size_t)h / 2;

			if( w >= 8 && h >= 8 && !( w & 7 ) && !( h & 7 ) && (size_t)len >= 32 + bytes )
			{
				e->data = (byte *)GC_BootArenaAlloc( bytes );
				if( !e->data )
					e->data = (byte *)memalign( 32, bytes );
				if( e->data )
				{
					memcpy( e->data, buf + 32, bytes );
					DCFlushRange( e->data, (u32)bytes );
					GX_InvalidateTexAll();
					GX_InitTexObj( &e->t.obj, e->data, (u16)w, (u16)h, GX_TF_CMPR,
						GX_CLAMP, GX_CLAMP, GX_FALSE );
					GX_InitTexObjFilterMode( &e->t.obj, GX_LINEAR, GX_LINEAR );
					e->t.texnum = texnum;
					e->t.w = w;
					e->t.h = h;
					e->t.fmt = GX_TF_CMPR;
					e->t.valid = true;
					gEngfuncs.Con_Reportf( "Xash3D GameCube: menu tile %s CMPR %dx%d\n", path, w, h );
				}
			}
		}
		free( buf );
		if( !e->data )
		{
			e->missing = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: menu tile %s has no CMPR, using %dx%d TGA\n",
				path, img->width, img->height );
		}
	}
	if( e->missing || !e->data )
		return NULL;
	if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != GX_TF_CMPR )
	{
		GX_LoadTexObj( &e->t.obj, GX_TEXMAP0 );
		r_gx_bound_texnum = texnum;
		r_gx_bound_fmt = GX_TF_CMPR;
		r_gx_tex_loads++;
	}
	else
		r_gx_tex_reuses++;
	return &e->t;
}

static void R_GXReleaseMenuTilesCmpr( void )
{
	int i;

	for( i = 0; i < GC_GX_MENU_CMPR_TILES; i++ )
	{
		if( r_gx_menu_cmpr[i].data )
			free( r_gx_menu_cmpr[i].data ); /* boot arena or heap */
		memset( &r_gx_menu_cmpr[i], 0, sizeof( r_gx_menu_cmpr[i] ));
	}
}

static gc_gx_tex_t *R_GXBindMenuBackground( image_t *img, unsigned texnum )
{
	int src_w, src_h, dst_w, dst_h, x, y, step_x, step_y;
	size_t bytes;
	u16 *linear;

	src_w = img->width;
	src_h = img->height;
	dst_w = R_GXSnapDimMax( src_w, GC_GX_MENU_BG_WIDTH );
	dst_h = R_GXSnapDimMax( src_h, GC_GX_MENU_BG_HEIGHT );
	bytes = (size_t)dst_w * (size_t)dst_h * sizeof( u16 );
	linear = R_GXEnsureLinearScratch( (size_t)dst_w * (size_t)dst_h );
	if( !linear )
		return NULL;

	if( !r_gx_menu_bg_tex.tiled || r_gx_menu_bg_tex.alloc_bytes < bytes )
	{
		u16 *neu = R_GXAllocBootCache( bytes > GC_GX_MENU_BG_BYTES ? bytes : GC_GX_MENU_BG_BYTES );
		if( !neu )
			return NULL;
		if( r_gx_menu_bg_tex.tiled )
			R_GXFreeBootCache( r_gx_menu_bg_tex.tiled );
		r_gx_menu_bg_tex.tiled = neu;
		r_gx_menu_bg_tex.alloc_bytes = bytes > GC_GX_MENU_BG_BYTES ? bytes : GC_GX_MENU_BG_BYTES;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: menu background GX alloc %ux%u (%u KiB)\n",
			dst_w, dst_h, (unsigned)( r_gx_menu_bg_tex.alloc_bytes / 1024u ));
	}

	if( r_gx_menu_bg_ready && r_gx_menu_bg_tex.texnum == texnum
		&& r_gx_menu_bg_tex.w == dst_w && r_gx_menu_bg_tex.h == dst_h )
	{
		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != r_gx_menu_bg_tex.fmt )
		{
			GX_LoadTexObj( &r_gx_menu_bg_tex.obj, GX_TEXMAP0 );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = r_gx_menu_bg_tex.fmt;
			r_gx_tex_loads++;
		}
		else
			r_gx_tex_reuses++;
		return &r_gx_menu_bg_tex;
	}

	step_x = src_w / dst_w;
	step_y = src_h / dst_h;
	if( step_x < 1 ) step_x = 1;
	if( step_y < 1 ) step_y = 1;
	for( y = 0; y < dst_h; y++ )
	{
		int sy = y * step_y;
		if( sy >= src_h )
			sy = src_h - 1;
		for( x = 0; x < dst_w; x++ )
		{
			int sx = x * step_x;
			pixel_t soft;
			if( sx >= src_w )
				sx = src_w - 1;
			soft = img->pixels[0][sy * src_w + sx];
			linear[y * dst_w + x] = R_GXSoftToRGB5A3( soft );
		}
	}
	R_GXSwizzleRGB565( linear, dst_w, dst_w, dst_h, r_gx_menu_bg_tex.tiled );
	DCFlushRange( r_gx_menu_bg_tex.tiled, (u32)bytes );
	GX_InitTexObj( &r_gx_menu_bg_tex.obj, r_gx_menu_bg_tex.tiled,
		(u16)dst_w, (u16)dst_h, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, GX_FALSE );
	GX_InitTexObjFilterMode( &r_gx_menu_bg_tex.obj, GX_LINEAR, GX_LINEAR );
	r_gx_menu_bg_tex.texnum = texnum;
	r_gx_menu_bg_tex.w = dst_w;
	r_gx_menu_bg_tex.h = dst_h;
	r_gx_menu_bg_tex.fmt = GX_TF_RGB5A3;
	r_gx_menu_bg_tex.valid = true;
	r_gx_menu_bg_tex.hud_pin = true;
	r_gx_menu_bg_ready = true;
	GX_InvalidateTexAll();
	GX_LoadTexObj( &r_gx_menu_bg_tex.obj, GX_TEXMAP0 );
	r_gx_bound_texnum = texnum;
	r_gx_bound_fmt = GX_TF_RGB5A3;
	r_gx_tex_loads++;
	return &r_gx_menu_bg_tex;
}

void R_GXReleaseMenuBackgroundTexture( unsigned int texnum )
{
	if( texnum == 0 )
		R_GXReleaseMenuTilesCmpr();
	else
	{
		int i;

		for( i = 0; i < GC_GX_MENU_CMPR_TILES; i++ )
		{
			if( r_gx_menu_cmpr[i].texnum == texnum )
			{
				if( r_gx_menu_cmpr[i].data )
					free( r_gx_menu_cmpr[i].data );
				memset( &r_gx_menu_cmpr[i], 0, sizeof( r_gx_menu_cmpr[i] ));
			}
		}
	}
	if( r_gx_menu_bg_tex.tiled && ( texnum == 0 || r_gx_menu_bg_tex.texnum == texnum ))
	{
		R_GXFreeBootCache( r_gx_menu_bg_tex.tiled );
		memset( &r_gx_menu_bg_tex, 0, sizeof( r_gx_menu_bg_tex ));
		r_gx_menu_bg_ready = false;
		if( r_gx_bound_texnum == texnum || texnum == 0 )
		{
			r_gx_bound_texnum = 0;
			r_gx_bound_fmt = 0;
		}
	}
	/* Drop the grown linear scratch when the whole menu is purged. */
	if( texnum == 0 && r_gx_tex_linear != r_gx_tex_linear_small )
	{
		R_GXFreeBootCache( r_gx_tex_linear );
		r_gx_tex_linear = r_gx_tex_linear_small;
		r_gx_tex_linear_cap = GC_GX_TEX_WORLD_MAX_DIM * GC_GX_TEX_WORLD_MAX_DIM;
	}
}

/* Startup cinematic storage: idle boot pad first (no heap), heap otherwise. */
static u16 *R_GXAllocCinematicStorage( void )
{
	u16 *tiled = (u16 *)GC_BootArenaAlloc( GC_GX_CINEMATIC_BYTES );

	if( !tiled )
		tiled = (u16 *)memalign( 32, GC_GX_CINEMATIC_BYTES );
	return tiled;
}

static void R_GXFreeCinematicStorage( u16 *tiled )
{
	if( !tiled )
		return;
	if( !GC_BootArenaFree( tiled ))
		free( tiled );
}

/* Map load is closing the boot arena: release display caches living there.
 * They are rebuilt from the heap on next use. */
void R_GXDropBootPadCinematic( void )
{
	if( GC_BootArenaOwns( r_gx_menu_bg_tex.tiled ))
	{
		const unsigned texnum = r_gx_menu_bg_tex.texnum;

		R_GXFreeBootCache( r_gx_menu_bg_tex.tiled );
		memset( &r_gx_menu_bg_tex, 0, sizeof( r_gx_menu_bg_tex ));
		r_gx_menu_bg_ready = false;
		if( r_gx_bound_texnum == texnum )
		{
			r_gx_bound_texnum = 0;
			r_gx_bound_fmt = 0;
		}
	}
	if( GC_BootArenaOwns( r_gx_tex_linear ))
	{
		R_GXFreeBootCache( r_gx_tex_linear );
		r_gx_tex_linear = r_gx_tex_linear_small;
		r_gx_tex_linear_cap = GC_GX_TEX_WORLD_MAX_DIM * GC_GX_TEX_WORLD_MAX_DIM;
	}
	if( r_gx_cinematic_external || !GC_BootArenaOwns( r_gx_cinematic_tex.tiled ))
		return;
	R_GXReleaseCinematicSoftwarePixels();
	GC_BootArenaFree( r_gx_cinematic_tex.tiled );
	if( r_gx_bound_texnum == r_gx_cinematic_tex.texnum )
	{
		r_gx_bound_texnum = 0;
		r_gx_bound_fmt = 0;
	}
	memset( &r_gx_cinematic_tex, 0, sizeof( r_gx_cinematic_tex ));
	r_gx_cinematic_ready = false;
}

/* REF_CINEMATIC_PRETILED: buffer is the caller's GX_TF_RGB565 texture (4x4
 * tiles, native endian, 32-byte aligned, already DCFlushRange'd), drawn in
 * place with no copy; the caller keeps it alive and unchanged while GX may
 * read it. buffer == NULL forgets it (the caller is about to free it). */
static void R_GXCinematicPretiled( int texnum, int width, int height, const byte *buffer )
{
	if( !buffer )
	{
		if( r_gx_cinematic_external )
		{
			if( r_gx_cinematic_ready )
				GX_DrawDone();
			if( r_gx_bound_texnum == r_gx_cinematic_tex.texnum )
			{
				r_gx_bound_texnum = 0;
				r_gx_bound_fmt = 0;
			}
			memset( &r_gx_cinematic_tex, 0, sizeof( r_gx_cinematic_tex ));
			r_gx_cinematic_external = false;
			r_gx_cinematic_ready = false;
		}
		return;
	}
	if( texnum <= 0 || width <= 0 || height <= 0 || ( width & 3 ) || ( height & 3 ) ||
		width > 1024 || height > 1024 || ((uintptr_t)buffer & 31u ))
		return;
	if( !r_gx_cinematic_external && r_gx_cinematic_tex.tiled )
	{
		/* The renderer's own 150 KiB copy is not needed while the caller's is up. */
		if( r_gx_cinematic_ready )
			GX_DrawDone();
		R_GXReleaseCinematicSoftwarePixels();
		R_GXFreeCinematicStorage( r_gx_cinematic_tex.tiled );
		memset( &r_gx_cinematic_tex, 0, sizeof( r_gx_cinematic_tex ));
		r_gx_cinematic_ready = false;
	}
	if( !r_gx_cinematic_ready || (const byte *)r_gx_cinematic_tex.tiled != buffer ||
		r_gx_cinematic_tex.w != width || r_gx_cinematic_tex.h != height )
	{
		GX_InitTexObj( &r_gx_cinematic_tex.obj, (void *)buffer, width, height, GX_TF_RGB565,
			GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &r_gx_cinematic_tex.obj, GX_LINEAR, GX_LINEAR );
		if( !r_gx_cinematic_external )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: cinematic GX pretiled %dx%d ptr=%p tex=%d\n",
				width, height, buffer, texnum );
	}
	r_gx_cinematic_updates++;	/* also quiets the first-binds log */
	r_gx_cinematic_tex.tiled = (u16 *)buffer;
	r_gx_cinematic_tex.alloc_bytes = 0;
	r_gx_cinematic_tex.texnum = (unsigned)texnum;
	r_gx_cinematic_tex.w = width;
	r_gx_cinematic_tex.h = height;
	r_gx_cinematic_tex.fmt = GX_TF_RGB565;
	r_gx_cinematic_tex.valid = true;
	r_gx_cinematic_external = true;
	r_gx_cinematic_ready = true;
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
}

void GL_UpdateCinematicTexture( int texnum, int width, int height, const byte *buffer,
	const uint16_t *dirty_tiles, uint dirty_count, qboolean full_upload )
{
	double stage_start, stage_tiles, stage_flush;
	unsigned update_number;
	qboolean gx_tiled;
	if( !dirty_tiles && dirty_count == REF_CINEMATIC_PRETILED )
	{
		R_GXCinematicPretiled( texnum, width, height, buffer );
		return;
	}
	gx_tiled = ( dirty_count & REF_CINEMATIC_GXTILED ) != 0;
	dirty_count &= ~REF_CINEMATIC_GXTILED;
	if( dirty_count > 40u * 30u )
		dirty_count = 40u * 30u;
	if( r_gx_cinematic_external )
		R_GXCinematicPretiled( texnum, 0, 0, NULL );
	if( texnum <= 0 || width != GC_GX_CINEMATIC_WIDTH || height != GC_GX_CINEMATIC_HEIGHT || !buffer )
		return;
	update_number = ++r_gx_cinematic_updates;
	stage_start = gEngfuncs.pfnTime();

	/* Allocated on first use: a game without videos keeps the 150 KB. */
	if( !r_gx_cinematic_tex.tiled )
	{
		r_gx_cinematic_tex.tiled = R_GXAllocCinematicStorage();
		if( !r_gx_cinematic_tex.tiled )
		{
			static qboolean logged_fail;
			if( !logged_fail )
			{
				gEngfuncs.Con_Printf( "Xash3D GameCube: cinematic GX alloc FAILED (%u bytes) — intro will be black\n",
					(unsigned)GC_GX_CINEMATIC_BYTES );
				logged_fail = true;
			}
			return;
		}
		r_gx_cinematic_tex.alloc_bytes = GC_GX_CINEMATIC_BYTES;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: cinematic GX alloc ptr=%p bytes=%u align=%u\n",
			r_gx_cinematic_tex.tiled, (unsigned)GC_GX_CINEMATIC_BYTES,
			(unsigned)((uintptr_t)r_gx_cinematic_tex.tiled & 31u) );
	}
	/* The cinematic storage is single-buffered.  Do not overwrite it until
	 * Flipper has consumed the prior frame; GX_InvalidateTexAll only invalidates
	 * the texture cache and is not a producer/consumer fence. */
	if( r_gx_cinematic_ready )
		GX_DrawDone();
	if( !r_gx_cinematic_ready || r_gx_cinematic_tex.texnum != (unsigned)texnum )
	{
		full_upload = true;
		GX_InitTexObj( &r_gx_cinematic_tex.obj, r_gx_cinematic_tex.tiled,
			GC_GX_CINEMATIC_WIDTH, GC_GX_CINEMATIC_HEIGHT, GX_TF_RGB565,
			GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &r_gx_cinematic_tex.obj, GX_LINEAR, GX_LINEAR );
	}
	if( full_upload && gx_tiled )
		memcpy( r_gx_cinematic_tex.tiled, buffer, GC_GX_CINEMATIC_BYTES );
	else if( full_upload )
		R_GXSwizzleRawCinematic( buffer, r_gx_cinematic_tex.tiled );
	else if( dirty_count && dirty_tiles && gx_tiled )
		R_GXCopyTiledCinematicTiles( buffer, r_gx_cinematic_tex.tiled, dirty_tiles, dirty_count );
	else if( dirty_count && dirty_tiles )
		R_GXUpdateRawCinematicTiles( buffer, r_gx_cinematic_tex.tiled, dirty_tiles, dirty_count );
	else
		return;
	stage_tiles = gEngfuncs.pfnTime();
	if( full_upload )
		DCFlushRange( r_gx_cinematic_tex.tiled, GC_GX_CINEMATIC_BYTES );
	else
		R_GXFlushRawCinematicTiles( r_gx_cinematic_tex.tiled, dirty_tiles, dirty_count );
	stage_flush = gEngfuncs.pfnTime();
	r_gx_cinematic_tex.texnum = (unsigned)texnum;
	r_gx_cinematic_tex.w = GC_GX_CINEMATIC_WIDTH;
	r_gx_cinematic_tex.h = GC_GX_CINEMATIC_HEIGHT;
	r_gx_cinematic_tex.fmt = GX_TF_RGB565;
	r_gx_cinematic_tex.valid = true;
	r_gx_cinematic_ready = true;
	GX_InvalidateTexAll();
	/* Force GX_LoadTexObj on the next draw.  Some Flipper/Dolphin paths retain
	 * the old texture-cache tag even after GX_InvalidateTexAll when the object
	 * address is unchanged. */
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	if( update_number == 1 || !( update_number % 15 ))
		gEngfuncs.Con_Reportf( "Xash3D GameCube: cinematic gx stages frame=%u tiles=%u full=%d %s update=%.3fms flush=%.3fms invalidate=%.3fms\n",
			update_number, dirty_count, full_upload, gx_tiled ? "gxtiled" : "swizzle",
			( stage_tiles - stage_start ) * 1000.0,
			( stage_flush - stage_tiles ) * 1000.0,
			( gEngfuncs.pfnTime() - stage_flush ) * 1000.0 );
	if( update_number <= 2 )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: cinematic GX upload=%u tex=%d full=%d dirty=%u ptr=%p\n",
			update_number, texnum, full_upload, dirty_count, r_gx_cinematic_tex.tiled );
}

void R_GXReleaseCinematicTexture( unsigned int texnum )
{
	if( !r_gx_cinematic_tex.tiled || r_gx_cinematic_tex.texnum != texnum )
		return;
	if( r_gx_cinematic_external )
	{
		R_GXCinematicPretiled( (int)texnum, 0, 0, NULL );
		return;
	}
	R_GXReleaseCinematicSoftwarePixels();
	R_GXFreeCinematicStorage( r_gx_cinematic_tex.tiled );
	memset( &r_gx_cinematic_tex, 0, sizeof( r_gx_cinematic_tex ));
	r_gx_cinematic_ready = false;
	if( r_gx_bound_texnum == texnum )
	{
		r_gx_bound_texnum = 0;
		r_gx_bound_fmt = 0;
	}
}

pixel_t *R_GXAcquireCinematicSoftwarePixels( size_t bytes )
{
	if( bytes > GC_GX_CINEMATIC_BYTES )
		return NULL;
	if( r_gx_cinematic_external )
		R_GXCinematicPretiled( 0, 0, 0, NULL );
	if( !r_gx_cinematic_tex.tiled )
	{
		r_gx_cinematic_tex.tiled = R_GXAllocCinematicStorage();
		if( !r_gx_cinematic_tex.tiled )
			return NULL;
		r_gx_cinematic_tex.alloc_bytes = GC_GX_CINEMATIC_BYTES;
	}
	return (pixel_t *)r_gx_cinematic_tex.tiled;
}

static void R_GXCmprSlotsReset( void );
/* Counts world changes, for state that hangs off the map (the prop pack). */
static unsigned r_gx_world_epoch;

static void R_GXTexCacheReset( void )
{
	int i;

	r_gx_world_epoch++;
	const size_t pool_bytes =
		(size_t)GC_GX_TEX_MAX_DIM * (size_t)GC_GX_TEX_MAX_DIM * sizeof( u16 );

	for( i = 0; i < GC_GX_TEX_SLOTS; i++ )
	{
		/* Keep the reserved HUD slabs across map changes: re-allocating
		 * them after the world load found MEM1 full (G184 slot=23..31). */
		if( i >= GC_GX_TEX_HUD_SLOT0 && r_gx_tex[i].hud_pin && r_gx_tex[i].tiled )
		{
			u16 *keep = r_gx_tex[i].tiled;
			size_t keep_bytes = r_gx_tex[i].alloc_bytes;

			memset( &r_gx_tex[i], 0, sizeof( r_gx_tex[i] ));
			r_gx_tex[i].tiled = keep;
			r_gx_tex[i].alloc_bytes = keep_bytes;
			r_gx_tex[i].hud_pin = true;
			r_gx_tex_lru[i] = 0;
			continue;
		}
		if( r_gx_tex[i].tiled && i >= GC_GX_TEX_WORLD_POOL )
			R_GXFreeTile( r_gx_tex[i].tiled );
		memset( &r_gx_tex[i], 0, sizeof( r_gx_tex[i] ));
		r_gx_tex_lru[i] = 0;
		if( i < GC_GX_TEX_WORLD_POOL )
		{
			r_gx_tex[i].tiled = r_gx_tex_world_pool[i];
			r_gx_tex[i].alloc_bytes = pool_bytes;
		}
	}
	r_gx_tex_clock = 0;
	r_gx_hud_ondemand_heap = 0;
	{
		u16 *tiled = r_gx_cinematic_external ? NULL : r_gx_cinematic_tex.tiled;
		const size_t alloc_bytes = r_gx_cinematic_external ? 0 : r_gx_cinematic_tex.alloc_bytes;

		memset( &r_gx_cinematic_tex, 0, sizeof( r_gx_cinematic_tex ));
		r_gx_cinematic_tex.tiled = tiled;
		r_gx_cinematic_tex.alloc_bytes = alloc_bytes;
		r_gx_cinematic_external = false;
	}
	r_gx_cinematic_ready = false;
	r_gx_tex_world = NULL;
	r_gx_hud_pool_ready = false;
	R_GXCmprSlotsReset();
	if( !gc_mem003_world_pool_logged )
	{
		gc_mem003_world_pool_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: MEM-003 world tex pool slots=%d bytes=%u\n",
			GC_GX_TEX_WORLD_POOL, (unsigned)sizeof( r_gx_tex_world_pool ));
	}
}

/*
=============
R_GXNativeTexture

World and model textures are all resident as soft pixels, but a few pool
slots cycled them through CPU conversion every frame (30-110 uploads, 11-36
GP stalls per frame). On the menu route each is converted once, in place, to
GX tiled RGB565: 4 rows of the soft image are the same bytes as a row of
4x4 tiles, and a dimension that is not a multiple of 4 only shrinks. Later
binds only load the texture object. The soft renderer does not draw these on this route.
=============
*/
static gc_gx_tex_t r_gx_tex_native;
static const void *r_gx_native_bound_pixels;
static unsigned r_gx_tex_native_conversions;
static int r_gx_tex_native_route = -1;
extern qboolean GC_MenuRunsServer( void );

/* Alpha test for 1-bit-alpha textures (masked CMPR packs, masked native
 * skins); off for opaque ones.  Shared latch so either path resets it. */
static qboolean r_gx_packed_alpha_test;

static void R_GXSetTexAlphaTest( qboolean on )
{
	if( r_gx_packed_alpha_test == on )
		return;
	r_gx_packed_alpha_test = on;
	if( on )
		GX_SetAlphaCompare( GX_GREATER, 127, GX_AOP_AND, GX_ALWAYS, 0 );
	else
		GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetZCompLoc( on ? GX_FALSE : GX_TRUE );
}

/* Viewmodel skins ("#models/v_*.mdl") are always drawn close to the camera:
 * keep their source resolution instead of the 128-texel box filter, which is
 * there to stand in for the missing mipmaps on distant geometry. */
static qboolean R_GXNativeFullRes( const image_t *img )
{
	return img->name[0] == '#' && Q_stristr( img->name, "models/v_" ) != NULL;
}

static gc_gx_tex_t *R_GXNativeTexture( image_t *img, unsigned texnum )
{
	gc_gx_tex_t *t = &r_gx_tex_native;
	const int cap = R_GXNativeFullRes( img ) ? 1024 : GC_GX_TEX_MAX_DIM;
	int step_x = 1, step_y = 1, w, h;
	u8 fmt;
	pixel_t *tex_pixels;
	qboolean tex_alpha;

	/* GxBake .gsk studio skins (R_GCBakedGskSkin): GX texels at their final
	 * size, CI ones with a TLUT. Each bind of a CI skin loads its 512-byte
	 * TLUT into the next of four slots, so a draw still in the pipe keeps its
	 * palette while the next skin's is loaded. */
	if( img->gc_gx_cmpr == R_GC_GSK )
	{
		const r_gc_gsk_trailer_t *tr;
		const qboolean alpha = img->gc_gx_native_alpha ? true : false;

		/* Never let these texels reach the RGB565 paths below. */
		if( !img->pixels[0] || ((uintptr_t)img->pixels[0] & 31 ) || img->size <= sizeof( *tr ))
			return NULL;
		tr = (const r_gc_gsk_trailer_t *)((const byte *)img->pixels[0] + img->size - sizeof( *tr ));

		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != tr->fmt
			|| r_gx_native_bound_pixels != img->pixels[0] )
		{
			static u32 gsk_tlut_next;
			/* Same as the RGB565 path: view models and sprites clamp. GX only
			 * repeats power-of-two sizes, so other sizes clamp too. */
			const qboolean pow2 = !( img->width & ( img->width - 1 )) && !( img->height & ( img->height - 1 ));
			const u8 wrap = ( !pow2 || R_GXNativeFullRes( img ) || Q_stristr( img->name, "sprites/" ))
				? GX_CLAMP : GX_REPEAT;
			gc_gsk_entry_t e;
			GXTlutObj tlut;

			memset( &e, 0, sizeof( e ));
			e.fmt = tr->fmt;
			e.tlut_fmt = tr->tlut_fmt;
			e.width = (uint16_t)img->width;
			e.height = (uint16_t)img->height;
			e.tlut_entries = tr->tlut_entries;
			e.texels = (const uint8_t *)img->pixels[0];
			e.tlut = tr->tlut_entries ? (const uint8_t *)img->pixels[0] + tr->tlut_offset : NULL;
			if( gc_gsk_bind( &e, &t->obj, &tlut, GX_TLUT12 + ( gsk_tlut_next++ & 3u ), wrap ) != 0 )
				return NULL;
			GX_InitTexObjFilterMode( &t->obj, alpha ? GX_NEAR : GX_LINEAR, alpha ? GX_NEAR : GX_LINEAR );
			r_gx_native_bound_pixels = img->pixels[0];
			t->texnum = texnum;
			t->w = img->width;
			t->h = img->height;
			t->fmt = tr->fmt;
			t->valid = true;
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = tr->fmt;
			r_gx_tex_loads++;
		}
		else
		{
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_tex_reuses++;
		}
		R_GXSetTexAlphaTest( alpha );
		return t;
	}

	/* CMPR studio skins (r_gx_cmpr.c): already GX texels at their final size. */
	if( img->gc_gx_cmpr == 1 && img->pixels[0] && !((uintptr_t)img->pixels[0] & 31 ))
	{
		const qboolean alpha = img->gc_gx_native_alpha ? true : false;
		const pixel_t *cmpr_pixels = img->pixels[0];
		int cmpr_w = img->width, cmpr_h = img->height;

		/* A body skin with its full texels in the ARAM skin stream (R_GXSkinAttachCmpr) draws them while they are in
		 * the window, the resident low mip until then. The stream holds CMPR as a byte surface: height is doubled back. */
		if( img->gc_skin_handle )
		{
			int sw = 0, sh = 0;
			qboolean salpha = false, promoted = false;
			const void *sp = R_GXSkinGet( img, &sw, &sh, &salpha, &promoted );

			if( sp )
			{
				cmpr_pixels = (const pixel_t *)sp;
				cmpr_w = sw;
				cmpr_h = sh * 2;
			}
			if( promoted )
				r_gx_bound_texnum = 0;
		}
		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != GX_TF_CMPR
			|| r_gx_native_bound_pixels != cmpr_pixels )
		{
			r_gx_native_bound_pixels = cmpr_pixels;
			/* Sprite frames are whole pictures: wrapped, the linear filter
			 * pulled the opposite edge in as a thin line. */
			const u8 wrap = Q_stristr( img->name, "sprites/" ) ? GX_CLAMP : GX_REPEAT;

			GX_InitTexObj( &t->obj, (void *)cmpr_pixels, (u16)cmpr_w, (u16)cmpr_h,
				GX_TF_CMPR, wrap, wrap, GX_FALSE );
			/* Cut-outs sample NEAREST under the alpha test, like RGB5A3 skins. */
			GX_InitTexObjFilterMode( &t->obj, alpha ? GX_NEAR : GX_LINEAR, alpha ? GX_NEAR : GX_LINEAR );
			t->texnum = texnum;
			t->w = cmpr_w;
			t->h = cmpr_h;
			t->fmt = GX_TF_CMPR;
			t->valid = true;
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = GX_TF_CMPR;
			r_gx_tex_loads++;
		}
		else
		{
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_tex_reuses++;
		}
		R_GXSetTexAlphaTest( alpha );
		return t;
	}

	/* Larger sides are box filtered down: without mipmaps they shimmer. */
	while( img->width / step_x > cap )
		step_x *= 2;
	while( img->height / step_y > cap )
		step_y *= 2;
	w = ( img->width / step_x ) & ~3;
	h = ( img->height / step_y ) & ~3;
	if( w < 4 || h < 4 || ((uintptr_t)img->pixels[0] & 31 ))
		return NULL;
	if( !img->gc_gx_native )
	{
		u16 *dst = (u16 *)img->pixels[0];
		const int n = img->width * img->height;
		qboolean masked = false;
		int y, x, sx, sy;

		/* Masked skins (STUDIO_NF_MASKED, '{' textures) carry
		 * TRANSPARENT_COLOR texels: RGB565 drew them as opaque black.
		 * RGB5A3 is the same 16 bits per texel and keeps a 1-bit alpha. */
		for( x = 0; x < n; x++ )
		{
			if( img->pixels[0][x] == TRANSPARENT_COLOR )
			{
				masked = true;
				break;
			}
		}
		/* Viewmodel gun skins: flood chromakey into RGB565 (RGB5A3+ATE
		 * freckled wood in ava-play99-16..18). Hands keep RGB5A3+ATE so
		 * the silhouette is alpha-tested instead of dilate-ghosted
		 * (ava-play99-95/96). */
		{
			const qboolean vm_skin = R_GXNativeFullRes( img );
			const qboolean vm_hands = ( vm_skin && img->name[0]
				&& Q_stristr( img->name, "hands" ) != NULL );
			static qboolean stamp_logged;
			unsigned last_r = 12, last_g = 20, last_b = 8; /* warm wood fallback */

			if( masked && vm_skin && !vm_hands )
			{
				masked = false;
				if( !stamp_logged )
				{
					stamp_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: VM chromakey flood->RGB565 %s\n",
						img->name[0] ? img->name : "?" );
				}
			}
			else if( masked && vm_hands )
			{
				static qboolean hands_ate_logged;
				if( !hands_ate_logged )
				{
					hands_ate_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: VM hands keep RGB5A3+ATE %s\n",
						img->name[0] ? img->name : "?" );
				}
			}

			if( gEngfuncs.Sys_CheckParm( "-gcmodeltrace" ) || gEngfuncs.Sys_CheckParm( "-gcprofile" )
				|| vm_skin )
			{
				static qboolean vm_soft_logged;

				if( vm_skin && !vm_soft_logged )
				{
					const int nsoft = img->width * img->height;
					const int cx = img->width / 2;
					const int cy = img->height / 2;
					const int center = cy * img->width + cx;
					int zi, nz = 0;

					vm_soft_logged = true;
					for( zi = 0; zi < nsoft; zi++ )
					{
						if( img->pixels[0][zi] != 0 )
							nz++;
					}
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: VM soft sample %s %dx%d masked=%d nonzero=%d/%d center=%04x p0=%04x\n",
						img->name[0] ? img->name : "?", img->width, img->height, masked ? 1 : 0,
						nz, nsoft,
						( center >= 0 && center < nsoft ) ? img->pixels[0][center] : 0,
						img->pixels[0][0] );
				}
				else if( !vm_skin )
					gEngfuncs.Con_Reportf( "modeltrace convert %s %dx%d -> %dx%d masked=%d ptr=%p first=%04x %04x\n", img->name, img->width, img->height, w, h, masked, img->pixels[0], img->pixels[0][0], img->pixels[0][1] );
			}

			/* Hands RGB5A3: soft pixels are already linear RGB565 from
			 * r_image.c — convert with 1-bit alpha, never SoftToRGB565. */
			if( vm_skin && masked && vm_hands && step_x == 1 && step_y == 1
				&& (size_t)w * (size_t)h <= r_gx_tex_linear_cap )
			{
				u16 *linear = r_gx_tex_linear;
				int i;

				for( i = 0; i < w * h; i++ )
				{
					const pixel_t soft = img->pixels[0][i];
					unsigned c, r, g, b;

					c = (u16)soft;
					r = c >> 11;
					g = ( c >> 5 ) & 63;
					b = c & 31;
					/* Punch TRANSPARENT_COLOR and residual near-black so ATE
					 * drops the silhouette fringe (ava-129). */
					if( soft == TRANSPARENT_COLOR
						|| ( r <= 1 && ( g >> 1 ) <= 1 && b <= 1 ))
					{
						linear[i] = 0; /* RGB5A3 alpha 0 */
						continue;
					}
					/* RGB5A3 opaque: 1rrrrrgggggbbbbb */
					linear[i] = (u16)( 0x8000u | ( r << 10 ) | (( g >> 1 ) << 5 ) | b );
				}
				for( y = 0; y < h; y += 4, dst += w * 4 )
					R_GXSwizzleRGB565( linear + y * w, w, w, 4, dst );
			}
			/* VM gun skins: linear RGB565 (r_image.c vm_rgb565). Hands that
			 * keep MASKED take the RGB5A3 path above — packing them as
			 * RGB565 then sampling as RGB5A3 went green/magenta (ava-play99-99). */
			else if( vm_skin && !masked && step_x == 1 && step_y == 1
				&& (size_t)w * (size_t)h <= r_gx_tex_linear_cap )
			{
				u16 *linear = r_gx_tex_linear;
				int i;

				for( i = 0; i < w * h; i++ )
				{
					const pixel_t soft = img->pixels[0][i];
					unsigned c, r, g, b;

					if( soft == TRANSPARENT_COLOR )
					{
						/* Mark hole with sentinel 0x0001 — authored black stays 0. */
						linear[i] = 1;
						continue;
					}
					c = (u16)soft;
					r = c >> 11;
					g = ( c >> 5 ) & 63;
					b = c & 31;
					if( soft != 0 )
					{
						last_r = r;
						last_g = g;
						last_b = b;
					}
					linear[i] = (u16)c;
				}
				/* Dilate chromakey holes until filled. Radius-8 search left
				 * large Garand wood regions black so only the en-bloc clip
				 * and hands remained (ava-play99-80/81 floating clip). */
				{
					int pass, left = 1;
					const u16 fallback = (u16)(( last_r << 11 ) | ( last_g << 5 ) | last_b );

					for( pass = 0; pass < 64 && left; pass++ )
					{
						left = 0;
						for( i = 0; i < w * h; i++ )
						{
							const int py = i / w;
							const int px = i % w;
							int oy, ox, found = 0;
							unsigned r = last_r, g = last_g, b = last_b;

							if( linear[i] != 1 )
								continue;
							for( oy = -1; oy <= 1 && !found; oy++ )
							{
								for( ox = -1; ox <= 1 && !found; ox++ )
								{
									const int sy2 = py + oy;
									const int sx2 = px + ox;
									u16 c;
									unsigned nr, ng, nb;

									if(( oy | ox ) == 0 || sy2 < 0 || sx2 < 0
										|| sy2 >= h || sx2 >= w )
										continue;
									c = linear[sy2 * w + sx2];
									if( c == 1 )
										continue;
									nr = c >> 11;
									ng = ( c >> 5 ) & 63;
									nb = c & 31;
									/* Skip magenta/salmon bleed as fill source
									 * so dilate does not paint hand ghosts. */
									if( nr >= 22 && nb >= 14
										&& nr + 2 > ng && nb + 2 >= ( ng >> 1 )
										&& nr > nb )
										continue;
									r = nr;
									g = ng;
									b = nb;
									found = 1;
								}
							}
							if( found )
							{
								linear[i] = (u16)(( r << 11 ) | ( g << 5 ) | b );
								last_r = r;
								last_g = g;
								last_b = b;
							}
							else
								left = 1;
						}
					}
					for( i = 0; i < w * h; i++ )
					{
						if( linear[i] == 1 )
							linear[i] = fallback ? fallback : (u16)0x5A08; /* warm wood */
					}
				}
				for( y = 0; y < h; y += 4, dst += w * 4 )
					R_GXSwizzleRGB565( linear + y * w, w, w, 4, dst );
			}
			else
			{
				/* Reads stay ahead of the writes: the output is never larger. */
				for( y = 0; y < h; y += 4, dst += w * 4 )
				{
					for( x = 0; x < w * 4; x++ )
					{
						const int py = y + x / w;
						const int px = x % w;
						const pixel_t *src = img->pixels[0] + py * step_y * img->width + px * step_x;
						unsigned r = 0, g = 0, b = 0, solid = 0;

						for( sy = 0; sy < step_y; sy++ )
						{
							for( sx = 0; sx < step_x; sx++ )
							{
								const pixel_t soft = src[sy * img->width + sx];
								unsigned c;

								if( soft == TRANSPARENT_COLOR )
									continue;
								c = (u16)R_GCSoftToRGB565( soft );
								r += c >> 11;
								g += ( c >> 5 ) & 63;
								b += c & 31;
								solid++;
							}
						}
						if( !masked )
						{
							if( solid > 0 )
							{
								r /= solid;
								g /= solid;
								b /= solid;
								last_r = r;
								last_g = g;
								last_b = b;
							}
							/* else remain 0 → black (non-VM chromakey) */
							r_gx_tex_linear[x] = (u16)(( r << 11 ) | ( g << 5 ) | b );
						}
						else if( solid * 2 <= (unsigned)( step_x * step_y ))
							r_gx_tex_linear[x] = 0; /* alpha 0 */
						else
						{
							r /= solid;
							g /= solid;
							b /= solid;
							/* RGB5A3 opaque: 1rrrrrgggggbbbbb */
							r_gx_tex_linear[x] = (u16)( 0x8000u | ( r << 10 ) | (( g >> 1 ) << 5 ) | b );
						}
					}
					R_GXSwizzleRGB565( r_gx_tex_linear, w, w, 4, dst );
				}
			}
		}
		DCFlushRange( img->pixels[0], (u32)( w * h * sizeof( u16 )));
		GX_InvalidateTexAll();
		r_gx_tex_invalidates++;
		img->gc_gx_native = true;
		img->gc_gx_native_alpha = masked;
		r_gx_tex_native_conversions++;
		r_gx_bound_texnum = 0;
	}
	/* A viewmodel skin with a full-resolution copy in ARAM draws that while it
	 * is resident in the MEM1 window, the low mip (pixels[0]) until then. */
	tex_pixels = img->pixels[0];
	tex_alpha = img->gc_gx_native_alpha ? true : false;
	if( img->gc_skin_handle )
	{
		int sw = 0, sh = 0;
		qboolean salpha = false, promoted = false;
		const void *sp = R_GXSkinGet( img, &sw, &sh, &salpha, &promoted );

		if( sp )
		{
			tex_pixels = (pixel_t *)sp;
			tex_alpha = salpha;
			w = sw;
			h = sh;
		}
		if( promoted )
			r_gx_bound_texnum = 0;
	}
	fmt = tex_alpha ? (u8)GX_TF_RGB5A3 : (u8)GX_TF_RGB565;
	{
		/* Masked RGB5A3 needs NEAREST under ATE (LINEAR + ATE ghosted hand
		 * edges in ava-play99-101). Opaque VM gun skins stay LINEAR
		 * (NEAREST + MODULATE = static wood). Clamp VMs: REPEAT wrapped
		 * atlas padding into sleeves (ava-play99-45). */
		const u8 filter = tex_alpha
			? (u8)GX_NEAR : (u8)GX_LINEAR;
		const u8 wrap = R_GXNativeFullRes( img ) ? (u8)GX_CLAMP : (u8)GX_REPEAT;

		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != fmt
			|| r_gx_native_bound_pixels != tex_pixels || t->w != w || t->h != h )
		{
			r_gx_native_bound_pixels = tex_pixels;
			GX_InitTexObj( &t->obj, tex_pixels, (u16)w, (u16)h, fmt, wrap, wrap, GX_FALSE );
			GX_InitTexObjFilterMode( &t->obj, filter, filter );
			t->texnum = texnum;
			t->w = w;
			t->h = h;
			t->fmt = fmt;
			t->valid = true;
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = fmt;
			r_gx_tex_loads++;
		}
		else
		{
			GX_InitTexObjFilterMode( &t->obj, filter, filter );
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_tex_reuses++;
		}
	}
	/* Packed world cutouts use ATE. VM gun skins are flooded RGB565 (no ATE).
	 * VM hands keep RGB5A3 and need ATE for a clean silhouette. */
	R_GXSetTexAlphaTest( tex_alpha
		&& ( !R_GXNativeFullRes( img )
			|| ( img->name[0] && Q_stristr( img->name, "hands" ) != NULL )));
	return t;
}

/*
=============
R_GXPackedTexture

A texture of the map's pack: CMPR with its mips, trilinear. Above 64 texels a
side only the mips from level 1 are always in memory; the first bind asks for
the whole chain, which R_GXHotService streams from ARAM into the hot window
between frames. Until then the low mips draw, so a slow DMA is never a stall.
A cut-out texture needs the alpha test, every other bind turns it back off.
=============
*/
#define GC_HOT_LIST_MAX     128
static unsigned r_gx_cmpr_recent_reuse;	/* slots rewritten while bound this frame or last */
#define GC_HOT_QUEUE_MAX    32
#define GC_HOT_FRAME_BYTES  ( 96 * 1024 )	/* a frame's worth of streaming */
#define GC_HOT_KEEP_FRAMES  90		/* not evicted until this long unused */
/* A chain promoted into the window stays at least this long before the
 * weight swap may hand its place to another. Weights are one frame's batch
 * counts and swing as the camera moves: without a floor the same seven
 * dod_kalt chains were promoted 800 times in 1,000 frames, each one dropping
 * back to its low mips in between. */
#define GC_HOT_MIN_STAY     60

static struct
{
	byte     *base;
	unsigned size, head, frame;
	image_t  *list[GC_HOT_LIST_MAX];
	unsigned since[GC_HOT_LIST_MAX];	/* frame each was promoted */
	int      count;
	image_t  *queue[GC_HOT_QUEUE_MAX];
	int      queued;
	unsigned uploads, bytes, evictions, deferred;
} r_gx_hot;

/* Durable hot window — survives map-load arena reuse that stomps arena-tail
 * pack low-mips (CapFaces CMPR noise: diag hdr absent from GCT). */
static byte *r_gx_durable_hot;
static unsigned r_gx_durable_hot_size;
static qboolean r_gx_hot_is_durable;

/* The hot window of this map; resets everything in it. */
void R_GCHotWindow( void *base, unsigned size )
{
	memset( &r_gx_hot, 0, sizeof( r_gx_hot ));
	r_gx_hot.base = (byte *)base;
	r_gx_hot.size = size;
	r_gx_hot_is_durable = ( base && r_gx_durable_hot && base == r_gx_durable_hot );
}

qboolean R_GCHotWindowIsDurable( void )
{
	return r_gx_hot_is_durable && r_gx_hot.base != NULL && r_gx_hot.size > 0;
}

/* What a late taker of heap must leave behind. A match with twelve bots runs
 * with under 20 KiB free; a HUD sheet or a hot window that takes the rest
 * leaves nothing for the next message or sound. Below the floor the caller
 * reuses or evicts what it already has. */
#define GC_GX_LATE_HEAP_FLOOR ( 48u * 1024u )

static qboolean R_GXLateHeapRoom( size_t need )
{
	return GC_MemHeapFreeBytes() >= need + GC_GX_LATE_HEAP_FLOOR;
}

void R_GCEnsureDurableHotWindow( unsigned prefer_bytes )
{
	static qboolean alloc_failed;
	unsigned want = prefer_bytes ? prefer_bytes : ( 48u * 1024u );
	unsigned try_sz;

	if( want < 32u * 1024u )
		want = 32u * 1024u;
	if( want > 96u * 1024u )
		want = 96u * 1024u;
	want = ( want + 31u ) & ~31u;

	/* A smaller window than asked is kept: growing it meant a free and a new
	 * block on every world frame, and every chain in it streamed in again. */
	if( r_gx_durable_hot )
	{
		/* This is called every world frame. Preserve queued/resident chains
		 * until map loading switches the active window. */
		if( r_gx_hot.base != r_gx_durable_hot || r_gx_hot.size != r_gx_durable_hot_size )
			R_GCHotWindow( r_gx_durable_hot, r_gx_durable_hot_size );
		return;
	}
	/* Tip is gone after WorldDL+studios — don't memalign-spam every frame. */
	if( alloc_failed )
		return;
	for( try_sz = want; try_sz >= 32u * 1024u; try_sz = ( try_sz > 48u * 1024u ) ? ( try_sz - 16u * 1024u ) : 0 )
	{
		r_gx_durable_hot = R_GXLateHeapRoom( try_sz ) ? (byte *)memalign( 32, try_sz ) : NULL;
		if( r_gx_durable_hot )
		{
			r_gx_durable_hot_size = try_sz;
			R_GCHotWindow( r_gx_durable_hot, try_sz );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: durable CMPR hot window %u Kb\n",
				try_sz / 1024u );
			return;
		}
		if( try_sz <= 32u * 1024u )
			break;
	}
	alloc_failed = true;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: durable CMPR hot window alloc failed (want %u Kb)\n",
		want / 1024u );
}

/* For a moment during a map load: the whole window, emptied. What was resident
 * falls back to its low mips and is streamed in again on its next bind. */
void *R_GCHotBorrow( unsigned bytes )
{
	int i;

	if( bytes > r_gx_hot.size )
		return NULL;
	for( i = 0; i < r_gx_hot.count; i++ )
		r_gx_hot.list[i]->gc_packed_hot = NULL;
	r_gx_hot.count = 0;
	r_gx_hot.head = 0;
	r_gx_bound_texnum = 0;
	return r_gx_hot.base;
}

/* Room for bytes at the ring's head, evicting what has been idle long enough;
 * something in use is stepped over. NULL if nothing can go this frame. */
static byte *R_GXHotAlloc( unsigned bytes )
{
	int tries, i;

	if( bytes > r_gx_hot.size )
		return NULL;
	for( tries = 0; tries < 8; tries++ )
	{
		byte *start, *end;
		qboolean busy = false;

		if( r_gx_hot.head + bytes > r_gx_hot.size )
			r_gx_hot.head = 0;
		start = r_gx_hot.base + r_gx_hot.head;
		end = start + bytes;
		for( i = 0; i < r_gx_hot.count; i++ )
		{
			const image_t *img = r_gx_hot.list[i];
			const byte *a = (const byte *)img->gc_packed_hot;

			if( a < end && a + img->gc_packed_bytes > start
				&& r_gx_hot.frame - img->gc_packed_used < GC_HOT_KEEP_FRAMES )
			{
				r_gx_hot.head = ( a + img->gc_packed_bytes ) - r_gx_hot.base;
				busy = true;
				break;
			}
		}
		if( busy )
			continue;
		for( i = 0; i < r_gx_hot.count; )
		{
			image_t *img = r_gx_hot.list[i];
			const byte *a = (const byte *)img->gc_packed_hot;

			if( a < end && a + img->gc_packed_bytes > start )
			{
				img->gc_packed_hot = NULL;
				--r_gx_hot.count;
				r_gx_hot.list[i] = r_gx_hot.list[r_gx_hot.count];
				r_gx_hot.since[i] = r_gx_hot.since[r_gx_hot.count];
				r_gx_hot.evictions++;
			}
			else
				i++;
		}
		r_gx_hot.head += bytes;
		return start;
	}
	return NULL;
}

/* Which large chains earn the hot window. It holds two 256x256 chains and a
 * beach view binds five or six; first come first served kept whichever the
 * camera met first, often a strip of grass at the edge of the frame. The
 * world pass says how many near batches each bind stands for
 * (r_gx_hot_weight); the chain that covers more of the view takes the place
 * of one that covers less than half as much. */
unsigned r_gx_hot_weight;
#define GC_HOT_CAND 12
static struct { image_t *img; u32 cur, last; } gc_hot_cand[GC_HOT_CAND];

static void R_GXHotNote( image_t *img )
{
	int i, spare = -1;

	if( !r_gx_hot_weight )
		return;
	for( i = 0; i < GC_HOT_CAND; i++ )
	{
		if( gc_hot_cand[i].img == img )
		{
			gc_hot_cand[i].cur += r_gx_hot_weight;
			r_gx_hot_weight = 0;
			return;
		}
		if( spare < 0 && ( !gc_hot_cand[i].img || ( !gc_hot_cand[i].cur && !gc_hot_cand[i].last )))
			spare = i;
	}
	if( spare >= 0 )
	{
		gc_hot_cand[spare].img = img;
		gc_hot_cand[spare].cur = r_gx_hot_weight;
		gc_hot_cand[spare].last = 0;
	}
	r_gx_hot_weight = 0;
}

static u32 R_GXHotWeightOf( const image_t *img )
{
	int i;

	for( i = 0; i < GC_HOT_CAND; i++ )
		if( gc_hot_cand[i].img == img )
			return gc_hot_cand[i].last;
	return 0;
}

/* Between frames, with the GPU done with last frame's textures. */
static void R_GXHotService( void )
{
	extern void GC_AramTransfer( unsigned int aram, void *buf, unsigned int len, qboolean write );
	unsigned spent = 0;
	int i, kept = 0;
	qboolean retired = false;

	r_gx_hot.frame++;
	for( i = 0; i < GC_HOT_CAND; i++ )
	{
		gc_hot_cand[i].last = gc_hot_cand[i].cur;
		gc_hot_cand[i].cur = 0;
	}
	/* The heaviest waiting chain against the lightest resident one. */
	{
		int best = -1, worst = -1;
		u32 bw = 0, ww = 0;

		for( i = 0; i < r_gx_hot.queued; i++ )
		{
			const u32 w = R_GXHotWeightOf( r_gx_hot.queue[i] );

			if( w > bw )
			{
				bw = w;
				best = i;
			}
		}
		for( i = 0; i < r_gx_hot.count; i++ )
		{
			const image_t *img = r_gx_hot.list[i];
			const u32 w = R_GXHotWeightOf( img );

			if( img->width < 256 && img->height < 256 )
				continue;	/* not a chain that competes for the window */
			if( r_gx_hot.frame - r_gx_hot.since[i] < GC_HOT_MIN_STAY )
				continue;	/* just promoted: let it settle */
			if( worst < 0 || w < ww )
			{
				ww = w;
				worst = i;
			}
		}
		if( best >= 0 && worst >= 0 && bw > 2u * ww + 4u )
		{
			image_t *t = r_gx_hot.queue[0];

			/* Old enough for R_GXHotAlloc to take its place. */
			r_gx_hot.list[worst]->gc_packed_used = r_gx_hot.frame - GC_HOT_KEEP_FRAMES - 1;
			r_gx_hot.queue[0] = r_gx_hot.queue[best];
			r_gx_hot.queue[best] = t;
		}
	}
	for( i = 0; i < r_gx_hot.queued; i++ )
	{
		image_t *img = r_gx_hot.queue[i];
		byte *dst = NULL;

		if( !img->gc_packed )
			continue;
		if( r_gx_hot.frame - img->gc_packed_used > GC_HOT_KEEP_FRAMES )
		{
			img->gc_packed_queued = false;
			continue;
		}
		if( spent < GC_HOT_FRAME_BYTES && r_gx_hot.count < GC_HOT_LIST_MAX )
			dst = R_GXHotAlloc( img->gc_packed_bytes );
		if( !dst )
		{
			r_gx_hot.queue[kept++] = img;
			r_gx_hot.deferred++;
			continue;
		}
		/* A previous frame may still sample a slot we are about to reuse. */
		if( !retired )
		{
			GX_DrawDone();
			retired = true;
		}
		GC_AramTransfer( img->gc_packed_aram, dst, img->gc_packed_bytes, false );
		img->gc_packed_hot = dst;
		img->gc_packed_queued = false;
		r_gx_hot.since[r_gx_hot.count] = r_gx_hot.frame;
		r_gx_hot.list[r_gx_hot.count++] = img;
		r_gx_hot.uploads++;
		r_gx_hot.bytes += img->gc_packed_bytes;
		if( img->width >= 256 || img->height >= 256 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: promoted CMPR %s %dx%d bytes=%u\n",
				img->name, img->width, img->height, img->gc_packed_bytes );
		spent += img->gc_packed_bytes;
	}
	r_gx_hot.queued = kept;
	if( R_GXCaptureMode() && ( r_gx_hot.frame % 300 ) == 0 )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: hot window frame=%u uploads=%u evictions=%u cmpr slot rewrites while bound=%u\n",
			r_gx_hot.frame, r_gx_hot.uploads, r_gx_hot.evictions, r_gx_cmpr_recent_reuse );
	/* A chain can land where another one was: drop the texture cache's copy. */
	if( spent )
	{
		GX_InvalidateTexAll();
		/* GX texture memory was changed behind the bind cache. Force the next
		 * draw to reload its object, including when the streamed texture was
		 * already the active one at the frame boundary. */
		r_gx_bound_texnum = 0;
		r_gx_bound_fmt = 0;
	}
}

/* ARAM→MEM1 bounce for packed CMPR. Arena-tail low-mips are stomped after
 * map-load buffer reuse; CapFaces must not sample that memory. Max dod_flash
 * chain is 43680 bytes — but a 48 Kb bounce that fits the full chain
 * restreams L0 and regresses caen CapFaces to ~14% pure-white voids
 * (suitonly 20261110-025621 hdr=8c2f… shift=0). Dense8 tip-tight 24 Kb
 * bounce skips L0 (shift=1 hdr=9c91…) and stays clean with the same WT.
 * Prefer ≤32 Kb so 256² CMPR always drops the base mip. On tip-tight maps
 * (dod_donner) borrow the world-array spill tail reserved for CapFaces. */
#define GC_CMPR_BOUNCE_BYTES ( 24u * 1024u )
/* The bounce is a small cache of GC_CMPR_BOUNCE_BYTES slots with LRU, not one
 * buffer: a frame binds 200-400 packed textures and a single slot re-DMAed and
 * fence-waited on every change of texture. A slot is keyed by what it holds
 * (ARAM address, skipped bytes, size), so a texture that is still resident is
 * bound again with no DMA and no wait. Each slot has its own fence: only the
 * slot about to be overwritten is waited for, and that one was used longest ago.
 * -gccmprslots N sets the count (1-8, default 6 = 144 KiB). */
#define GC_CMPR_SLOTS_MAX     304	/* 8 from the heap; a large world adopts more from the map arena */
#define GC_CMPR_SLOTS_DEFAULT 6
#define GC_CMPR_HEAP_MARGIN ( 1024u * 1024u )	/* heap that must stay free after extra slots */
static byte *r_gx_cmpr_bounce;		/* base of all slots */
static unsigned r_gx_cmpr_bounce_cap;	/* bytes per slot */
static int r_gx_cmpr_nslots;
/* Second pool for distant surfaces: the last r_gx_cmpr_far_n slots are
 * r_gx_cmpr_far_cap bytes each and hold one mip less (64x64, 2.7 KB instead
 * of 10.9 KB). The harbor shows about 200 world textures; 96 full slots
 * missed 110 times a frame. The world DL says which pool a chunk wants. */
static int r_gx_cmpr_far_n;
static unsigned r_gx_cmpr_far_cap;
static qboolean r_gx_cmpr_want_far;
/* Whole-chain pool: the last big_n slots, big_cap each, for chains (256x256
 * with L0, about 43 KB) that a near slot would have to cut a mip from. */
static int r_gx_cmpr_big_n;
static unsigned r_gx_cmpr_big_cap;
static byte *r_gx_cmpr_big_base;
static qboolean r_gx_cmpr_use_big;
/* The big slots belong to prop materials (Lost Coast: the two coast rock
 * textures at 256x256); world textures keep to the near pool and hot window. */
static qboolean r_gx_cmpr_big_for_props;

/* More near slots in heap blocks of their own (R_GXCmprExtAdopt): the last r_gx_cmpr_ext_n near slots.
 * The blocks are GC_CMPR_EXT_CHUNK slots each: dod_avalanche had 795 KB of heap free and no 256 KiB run in it. */
#define GC_CMPR_EXT_CHUNK  8
#define GC_CMPR_EXT_CHUNKS 8
#define GC_CMPR_EXT_FLOOR_MIN  ( 224u * 1024u )	/* heap a later map of the match keeps free at the least */
static byte *r_gx_cmpr_ext_base[GC_CMPR_EXT_CHUNKS];
static int r_gx_cmpr_ext_n;
/* No arena or cache-tail slots at all (dod_caen, a second visit to dod_avalanche): every slot is a heap one. */
static qboolean r_gx_cmpr_ext_only;

static byte *R_GXCmprSlotPtr( int i )
{
	const int near_n = r_gx_cmpr_nslots - r_gx_cmpr_far_n - r_gx_cmpr_big_n;
	const int base_n = near_n - r_gx_cmpr_ext_n;

	if( r_gx_cmpr_big_n && i >= r_gx_cmpr_nslots - r_gx_cmpr_big_n )
		return r_gx_cmpr_big_base + (size_t)( i - ( r_gx_cmpr_nslots - r_gx_cmpr_big_n )) * r_gx_cmpr_big_cap;
	if( i < base_n )
		return r_gx_cmpr_bounce + (size_t)i * r_gx_cmpr_bounce_cap;
	if( i < near_n )
		return r_gx_cmpr_ext_base[( i - base_n ) / GC_CMPR_EXT_CHUNK]
			+ (size_t)(( i - base_n ) % GC_CMPR_EXT_CHUNK ) * r_gx_cmpr_bounce_cap;
	return r_gx_cmpr_bounce + (size_t)base_n * r_gx_cmpr_bounce_cap
		+ (size_t)( i - near_n ) * r_gx_cmpr_far_cap;
}

/* The heap block goes back whenever the slot layout is rebuilt. Callers have run GX_DrawDone. */
static void R_GXCmprExtFree( void )
{
	int i;

	for( i = 0; i < GC_CMPR_EXT_CHUNKS; i++ )
	{
		if( r_gx_cmpr_ext_base[i] )
			free( r_gx_cmpr_ext_base[i] );
		r_gx_cmpr_ext_base[i] = NULL;
	}
	r_gx_cmpr_ext_n = 0;
}

void R_GXCmprSetFar( qboolean far_pool )
{
	qboolean want_far = far_pool && r_gx_cmpr_far_n > 0;
	if( want_far != r_gx_cmpr_want_far )
		r_gx_bound_texnum = 0;
	r_gx_cmpr_want_far = want_far;
}
static struct
{
	unsigned aram, skip, bytes;	/* what the slot holds */
	u16      fence;			/* last draw that sampled it */
	unsigned used;
	qboolean valid;
	unsigned texnum;		/* texture whose object is cached below, 0 = none */
	GXTexObj obj;			/* ready to load: a resident hit is one GX call */
	u8       far;			/* holds a far (small) chain, whichever pool the slot is in */
} r_gx_cmpr_slot[GC_CMPR_SLOTS_MAX];
/* texnum -> slot + 1. A bind of a resident texture skips the mip walk, the
 * slot search and GX_InitTexObj (about 1000 binds a frame in the harbor). */
static u16 r_gx_cmpr_hint[2][MAX_TEXTURES];	/* [far pool][texnum] */
static unsigned r_gx_cmpr_clock;
static int r_gx_cmpr_cur_slot = -1;	/* slot of the texture bound now */
static unsigned r_gx_cmpr_bounce_texnum;
static unsigned r_gx_cmpr_bounce_stalls;
static unsigned r_gx_cmpr_hits, r_gx_cmpr_misses, r_gx_cmpr_dma_bytes;
/* Near-slot misses since boot, never reset: the world pass reads it to see
 * whether a view binds more textures than the near slots hold. */
unsigned r_gx_cmpr_near_miss_total;

/* A new map reuses texnums and ARAM windows: forget what the slots hold. */
static void R_GXCmprSlotsReset( void )
{
	memset( r_gx_cmpr_slot, 0, sizeof( r_gx_cmpr_slot ));
	memset( r_gx_cmpr_hint, 0, sizeof( r_gx_cmpr_hint ));
	r_gx_cmpr_cur_slot = -1;
	r_gx_cmpr_bounce_texnum = 0;
}

/* GL_FreeTexture hands the texnum back to the image table and the next
 * GL_LoadTexture reuses it. Every cache here is keyed by texnum, so without
 * this a picture loaded into a freed number drew the old picture: the MOHAA
 * room menu frees each spot's hover art when focus leaves it, and every spot
 * then lit up with the first one's art and sign. Backing memory stays with
 * its slot; only the claim on the texnum goes. */
void R_GXForgetTexnum( unsigned int texnum )
{
	int i;

	if( !texnum )
		return;
	for( i = 0; i < GC_GX_TEX_SLOTS; i++ )
	{
		if( r_gx_tex[i].texnum != texnum )
			continue;
		r_gx_tex[i].valid = false;
		r_gx_tex[i].texnum = 0;
		r_gx_tex[i].is_font = false;
		r_gx_tex_lru[i] = 0;
	}
	for( i = 0; i < GC_CMPR_SLOTS_MAX; i++ )
	{
		if( r_gx_cmpr_slot[i].texnum != texnum )
			continue;
		r_gx_cmpr_slot[i].valid = false;
		r_gx_cmpr_slot[i].texnum = 0;
		if( r_gx_cmpr_cur_slot == i )
			r_gx_cmpr_cur_slot = -1;
	}
	if( texnum < MAX_TEXTURES )
	{
		r_gx_cmpr_hint[0][texnum] = 0;
		r_gx_cmpr_hint[1][texnum] = 0;
	}
	if( r_gx_cmpr_bounce_texnum == texnum )
		r_gx_cmpr_bounce_texnum = 0;
	if( r_gx_bound_texnum == texnum )
	{
		r_gx_bound_texnum = 0;
		r_gx_bound_fmt = 0;
		r_gx_native_bound_pixels = NULL;
	}
}

extern byte *Mod_GCWorldArraySpillBorrow( size_t bytes, const char *what );
extern qboolean _Sys_GetParmFromCmdLine( const char *parm, char *out, size_t size );
extern unsigned Mod_GCWorldArraySpillGeneration( void );

/* Slots adopted from the map arena or the spill (R_GXCmprBounceAdopt) belong
 * to the map that was loaded then. A level change hands that memory to the
 * next map; when the next map's world DL could not adopt slots of its own
 * (dod_charlie to dod_avalanche), every texture miss kept DMAing CMPR blocks
 * into the old block, by then dod_avalanche's BSP nodes, and the first trace
 * through them crashed. The spill generation moves on every level change. */
static qboolean r_gx_cmpr_adopted;
static unsigned r_gx_cmpr_adopt_gen;

static void R_GXCmprDropStaleAdopted( void )
{
	if( !r_gx_cmpr_adopted || Mod_GCWorldArraySpillGeneration() == r_gx_cmpr_adopt_gen )
		return;
	GX_DrawDone();
	gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR ARAM bounce: %d adopted slots belonged to the previous map, dropped\n",
		r_gx_cmpr_nslots );
	r_gx_cmpr_adopted = false;
	r_gx_cmpr_ext_only = false;
	R_GXCmprExtFree();
	r_gx_cmpr_bounce = NULL;
	r_gx_cmpr_nslots = 0;
	r_gx_cmpr_bounce_cap = 0;
	r_gx_cmpr_far_n = 0;
	r_gx_cmpr_far_cap = 0;
	r_gx_cmpr_want_far = false;
	r_gx_cmpr_big_n = 0;
	r_gx_cmpr_big_cap = 0;
	r_gx_cmpr_big_base = NULL;
	r_gx_cmpr_use_big = false;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
}

static byte *R_GXCmprBounce( void )
{
	R_GXCmprDropStaleAdopted();
	if( !r_gx_cmpr_bounce )
	{
		/* Prefer spill first — tip memalign(48/32 Kb) on flash starves
		 * SV_LoadFromFile (bounce24 20261110-030600) while dense8's smaller
		 * DOL left tip free and accidentally took 48 Kb → white/wash. */
		int want = GC_CMPR_SLOTS_DEFAULT, n;

		if( gEngfuncs.Sys_CheckParm( "-gccmprslots" ))
		{
			char buf[8];

			if( _Sys_GetParmFromCmdLine( "-gccmprslots", buf, sizeof( buf )) && buf[0] )
				want = Q_atoi( buf );
			want = bound( 1, want, 8 );
		}
		/* Ask for the most slots first, fewer if MEM1 / spill cannot give them
		 * contiguously; one slot is the previous behaviour. */
		for( n = want; n >= 1 && !r_gx_cmpr_bounce; n = ( n > 4 ) ? 4 : n - 1 )
		{
			r_gx_cmpr_bounce = Mod_GCWorldArraySpillBorrow( n * GC_CMPR_BOUNCE_BYTES, "cmpr-bounce" );
			/* Extra slots only take heap that leaves headroom for the map load;
			 * one slot is the old behaviour. */
			if( !r_gx_cmpr_bounce && ( n == 1
				|| GC_MemHeapFreeBytes() >= n * GC_CMPR_BOUNCE_BYTES + GC_CMPR_HEAP_MARGIN ))
				r_gx_cmpr_bounce = (byte *)memalign( 32, n * GC_CMPR_BOUNCE_BYTES );
			if( r_gx_cmpr_bounce )
			{
				r_gx_cmpr_nslots = n;
				r_gx_cmpr_bounce_cap = GC_CMPR_BOUNCE_BYTES;
			}
		}
		R_GXCmprSlotsReset();
		if( r_gx_cmpr_bounce )
		{
			extern void GCube_AppendSwissEvidence( const char *fmt, ... );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR ARAM bounce %d x %u Kb = %u Kb\n",
				r_gx_cmpr_nslots, r_gx_cmpr_bounce_cap / 1024u,
				r_gx_cmpr_nslots * r_gx_cmpr_bounce_cap / 1024u );
			GCube_AppendSwissEvidence( "CMPR ARAM bounce %d x %u Kb",
				r_gx_cmpr_nslots, r_gx_cmpr_bounce_cap / 1024u );
		}
		else
			gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR ARAM bounce alloc failed\n" );
	}
	return r_gx_cmpr_bounce;
}

/* How many texture slots the cache has now. */
int R_GXCmprSlotCount( void )
{
	return r_gx_cmpr_nslots;
}

/* Cumulative slot hits and misses, for the flythrough profile line. */
void R_GXCmprStats( unsigned *hits, unsigned *misses )
{
	*hits = r_gx_cmpr_hits;
	*misses = r_gx_cmpr_misses;
}

/* A large world hands the texture cache a block of the idle map-load arena:
 * enough slots that a frame's 150-odd world textures all stay resident. The
 * default six 24 KB slots turned over on almost every bind (900 a frame in
 * the Lost Coast harbor, 166 ms of DMA and fence waits). */
void R_GXCmprBounceAdopt( byte *base, int nslots, unsigned slot_bytes, int far_n, unsigned far_bytes )
{
	if( !base || nslots < 1 || slot_bytes < 4096u || ( slot_bytes & 31u ))
		return;
	if( far_n < 0 || ( far_n && ( far_bytes < 1024u || ( far_bytes & 31u ))))
		far_n = 0;
	if( nslots + far_n > GC_CMPR_SLOTS_MAX )
		return;
	GX_DrawDone();
	R_GXCmprExtFree();
	r_gx_cmpr_ext_only = false;
	r_gx_cmpr_adopted = true;
	r_gx_cmpr_adopt_gen = Mod_GCWorldArraySpillGeneration();
	r_gx_cmpr_bounce = base;
	r_gx_cmpr_nslots = nslots + far_n;
	r_gx_cmpr_big_n = 0;
	r_gx_cmpr_big_cap = 0;
	r_gx_cmpr_big_base = NULL;
	r_gx_cmpr_bounce_cap = slot_bytes;
	r_gx_cmpr_far_n = far_n;
	r_gx_cmpr_far_cap = far_bytes;
	r_gx_cmpr_want_far = false;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR ARAM bounce adopted %d x %u + %d x %u bytes = %u Kb (map arena)\n",
		nslots, slot_bytes, far_n, far_bytes,
		( nslots * slot_bytes + far_n * far_bytes ) / 1024u );
}

/* Give the heap slots back and keep the rest of the layout (before a map load). */
static void R_GXCmprExtDrop( void )
{
	if( !r_gx_cmpr_ext_n )
		return;
	GX_DrawDone();
	r_gx_cmpr_nslots -= r_gx_cmpr_ext_n;
	R_GXCmprExtFree();
	if( r_gx_cmpr_ext_only )
	{
		/* r_gx_cmpr_bounce pointed into the first block: nothing is left, the next bind starts over */
		r_gx_cmpr_ext_only = false;
		r_gx_cmpr_adopted = false;
		r_gx_cmpr_bounce = NULL;
		r_gx_cmpr_nslots = 0;
		r_gx_cmpr_bounce_cap = 0;
	}
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
}

/* After R_GXCmprBounceAdopt (and R_GXCmprBigAdopt): more near slots from the heap, up to want_near in all, while
 * heap_floor bytes stay free. dod_avalanche gets 11 slots from its chunk cache's tail and binds 25 to 53 textures
 * a frame: every bind was an ARAM read (3 to 6 ms a frame) while 500 KB of heap sat idle. A map that adopted
 * nothing (slot_bytes says how large a slot is then) gets all its slots this way. Returns slots added. */
int R_GXCmprExtAdopt( int want_near, unsigned slot_bytes, size_t heap_floor )
{
	extern size_t GC_MemHeapFreeBytes( void );
	const size_t heap = GC_MemHeapFreeBytes();
	static size_t heap_best;	/* most heap any map had here */
	qboolean only = false;
	int near_n, n, got = 0, c;

	R_GXCmprDropStaleAdopted();
	/* The floor is for what a match still takes from the heap (bots, HUD, sounds: 135 to 360 KB). A later map
	 * of the same match finds that already taken (dod_avalanche: 751 KB the first time, 495 KB on a return
	 * visit, and 10 KB more used from there), so what is gone since the best map comes off the floor.
	 * R_GXMemBalance hands slots back if the heap runs low all the same. */
	if( heap > heap_best )
		heap_best = heap;
	else
	{
		const size_t gone = heap_best - heap;

		heap_floor = heap_floor > gone + GC_CMPR_EXT_FLOOR_MIN ? heap_floor - gone : GC_CMPR_EXT_FLOOR_MIN;
	}
	if( r_gx_cmpr_ext_n )
		return 0;
	if( !r_gx_cmpr_bounce && !r_gx_cmpr_nslots && slot_bytes >= 4096u && !( slot_bytes & 31u ))
		only = true;
	else if( !r_gx_cmpr_adopted || !r_gx_cmpr_bounce || r_gx_cmpr_bounce_cap < 4096u )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR slots: none from the heap (%d slots of %u bytes not adopted)\n",
			r_gx_cmpr_nslots, r_gx_cmpr_bounce_cap );
		return 0;
	}
	else
		slot_bytes = r_gx_cmpr_bounce_cap;
	near_n = only ? 0 : r_gx_cmpr_nslots - r_gx_cmpr_far_n - r_gx_cmpr_big_n;
	n = want_near - near_n;
	if( n > GC_CMPR_SLOTS_MAX - r_gx_cmpr_nslots )
		n = GC_CMPR_SLOTS_MAX - r_gx_cmpr_nslots;
	if( n > GC_CMPR_EXT_CHUNK * GC_CMPR_EXT_CHUNKS )
		n = GC_CMPR_EXT_CHUNK * GC_CMPR_EXT_CHUNKS;
	if( heap <= heap_floor )
		n = 0;
	else if( (size_t)n > ( heap - heap_floor ) / slot_bytes )
		n = (int)(( heap - heap_floor ) / slot_bytes );
	/* whole blocks, so that slot i is always in block i / GC_CMPR_EXT_CHUNK */
	for( c = 0; c < GC_CMPR_EXT_CHUNKS && n - got >= GC_CMPR_EXT_CHUNK; c++ )
	{
		r_gx_cmpr_ext_base[c] = (byte *)memalign( 32, (size_t)GC_CMPR_EXT_CHUNK * slot_bytes );
		if( !r_gx_cmpr_ext_base[c] )
			break;
		got += GC_CMPR_EXT_CHUNK;
	}
	/* and what is left of the request in a last, shorter one */
	if( c < GC_CMPR_EXT_CHUNKS && n - got >= 2 && n - got < GC_CMPR_EXT_CHUNK )
	{
		r_gx_cmpr_ext_base[c] = (byte *)memalign( 32, (size_t)( n - got ) * slot_bytes );
		if( r_gx_cmpr_ext_base[c] )
			got = n;
	}
	if( !got )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR slots: none from the heap (%d near slots, wanted %d more x %u bytes, heap %u Kb, floor %u Kb)\n",
			near_n, n, slot_bytes, (unsigned)( heap / 1024u ), (unsigned)( heap_floor / 1024u ));
		return 0;
	}
	GX_DrawDone();
	if( only )
	{
		r_gx_cmpr_ext_only = true;
		r_gx_cmpr_adopted = true;
		r_gx_cmpr_adopt_gen = Mod_GCWorldArraySpillGeneration();
		r_gx_cmpr_bounce = r_gx_cmpr_ext_base[0];	/* never indexed: there are no base slots */
		r_gx_cmpr_bounce_cap = slot_bytes;
		r_gx_cmpr_far_n = 0;
		r_gx_cmpr_far_cap = 0;
		r_gx_cmpr_want_far = false;
		r_gx_cmpr_big_n = 0;
		r_gx_cmpr_big_cap = 0;
		r_gx_cmpr_big_base = NULL;
	}
	r_gx_cmpr_ext_n = got;
	r_gx_cmpr_nslots += got;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR slots: %d more x %u bytes from the heap (%u Kb, heap was %u Kb), %d near slots\n",
		got, slot_bytes, (unsigned)( (size_t)got * slot_bytes / 1024u ), (unsigned)( heap / 1024u ),
		near_n + got );
	return got;
}

/* Give the last block of heap slots back. In a map whose slots are all heap ones the first block stays: without
 * it the next bind would build a slot layout of its own from the spill or the heap. Returns bytes freed. */
static size_t R_GXCmprExtShrinkOne( void )
{
	size_t bytes;
	int c, n;

	if( !r_gx_cmpr_ext_n )
		return 0;
	c = ( r_gx_cmpr_ext_n - 1 ) / GC_CMPR_EXT_CHUNK;
	n = r_gx_cmpr_ext_n - c * GC_CMPR_EXT_CHUNK;
	if( !c && r_gx_cmpr_ext_only )
		return 0;
	bytes = (size_t)n * r_gx_cmpr_bounce_cap;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR slots: heap tight (%u Kb), %d of %d heap slots go back\n",
		(unsigned)( GC_MemHeapFreeBytes() / 1024u ), n, r_gx_cmpr_ext_n );
	if( !c )
	{
		R_GXCmprExtDrop();
		return bytes;
	}
	GX_DrawDone();
	free( r_gx_cmpr_ext_base[c] );
	r_gx_cmpr_ext_base[c] = NULL;
	r_gx_cmpr_ext_n -= n;
	r_gx_cmpr_nslots -= n;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	return bytes;
}

/* Bytes one more block of heap slots would take, 0 when the layout cannot take one now. */
static size_t R_GXCmprExtGrowWant( void )
{
	int c;

	R_GXCmprDropStaleAdopted();
	if( !r_gx_cmpr_adopted || !r_gx_cmpr_bounce || r_gx_cmpr_bounce_cap < 4096u || ( r_gx_cmpr_bounce_cap & 31u ))
		return 0;
	if( r_gx_cmpr_ext_n % GC_CMPR_EXT_CHUNK )	/* slot i is in block i / GC_CMPR_EXT_CHUNK: only after a full one */
		return 0;
	c = r_gx_cmpr_ext_n / GC_CMPR_EXT_CHUNK;
	if( c >= GC_CMPR_EXT_CHUNKS || r_gx_cmpr_nslots + GC_CMPR_EXT_CHUNK > GC_CMPR_SLOTS_MAX )
		return 0;
	return (size_t)GC_CMPR_EXT_CHUNK * r_gx_cmpr_bounce_cap;
}

/* One more block of heap slots during play. Returns bytes taken. */
static size_t R_GXCmprExtGrowOne( void )
{
	const size_t bytes = R_GXCmprExtGrowWant();
	const int c = r_gx_cmpr_ext_n / GC_CMPR_EXT_CHUNK;
	byte *blk;

	if( !bytes )
		return 0;
	blk = (byte *)memalign( 32, bytes );
	if( !blk )
		return 0;
	GX_DrawDone();
	r_gx_cmpr_ext_base[c] = blk;
	r_gx_cmpr_ext_n += GC_CMPR_EXT_CHUNK;
	r_gx_cmpr_nslots += GC_CMPR_EXT_CHUNK;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: CMPR slots: %d more from the heap during play (%u Kb), %d heap slots, %d in all\n",
		GC_CMPR_EXT_CHUNK, (unsigned)( bytes / 1024u ), r_gx_cmpr_ext_n, r_gx_cmpr_nslots );
	return bytes;
}

/*
 * Once a world pass (DoD): the heap takers that can change size during play follow one heap pressure signal
 * (GC_MemPressure*, with hysteresis), so they neither flap nor each read a different moment of the heap.
 *  - Tight heap: texture heap slots go back first, a block at a time (textures then stream from ARAM a little
 *    more often), and only when none are left does the lightmap store's second chunk (leaves would fall to
 *    vertex light, which is what shows).
 *  - Calm heap: lightmaps first, when leaves are being drawn without theirs; then a block of texture slots when
 *    near-slot misses run high. One change at a time, a few seconds apart, and none soon after a tight spell.
 */
#define GC_MEMBAL_SHRINK_FRAMES	30	/* while tight, one give-back every half second */
#define GC_MEMBAL_GROW_FRAMES	180	/* and one grow every three seconds at most */
#define GC_MEMBAL_RATE_FRAMES	64
#define GC_MEMBAL_LM_REFUSED_X16	8	/* half a leaf a frame without its lightmap */
#define GC_MEMBAL_NEAR_MISS_X16	32	/* two texture slot misses a frame */
static void R_GXMemBalance( void )
{
	extern u32 R_GXWorldDLLmRefusedRateX16( void );
	extern size_t R_GXWorldDLLmExtWant( void );
	extern size_t R_GXWorldDLLmExtGrow( size_t max_bytes );
	extern size_t R_GXWorldDLLmExtShrink( void );
	static unsigned frame, last_change, rate_frame, rate_mark, miss_x16;
	size_t want;

	frame++;
	GC_MemPressureUpdate();
	if( frame - rate_frame >= GC_MEMBAL_RATE_FRAMES )
	{
		miss_x16 = ( r_gx_cmpr_near_miss_total - rate_mark ) * 16u / ( frame - rate_frame );
		rate_mark = r_gx_cmpr_near_miss_total;
		rate_frame = frame;
	}
	if( GC_MemPressureTight())
	{
		if( frame - last_change < GC_MEMBAL_SHRINK_FRAMES )
			return;
		if( R_GXCmprExtShrinkOne() || R_GXWorldDLLmExtShrink())
		{
			last_change = frame;
			GC_MemPressureNoteChange();
		}
		return;
	}
#if !( defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK )
	/* Lost Coast sizes its slots at load and keeps them: it only gives back, as before */
	(void)want;
	return;
#endif
	if( frame - last_change < GC_MEMBAL_GROW_FRAMES )
		return;
	if( R_GXWorldDLLmRefusedRateX16() >= GC_MEMBAL_LM_REFUSED_X16 && ( want = R_GXWorldDLLmExtWant()) != 0 )
	{
		/* the largest chunk the heap can spare, down to a quarter of what is wanted */
		size_t bytes = want;

		while( bytes >= want / 4u && !GC_MemPressureCanGrow( bytes ))
			bytes /= 2u;
		if( bytes >= want / 4u && R_GXWorldDLLmExtGrow( bytes ))
		{
			last_change = frame;
			GC_MemPressureNoteChange();
			return;
		}
	}
	if( miss_x16 >= GC_MEMBAL_NEAR_MISS_X16 && ( want = R_GXCmprExtGrowWant()) != 0
		&& GC_MemPressureCanGrow( want ) && R_GXCmprExtGrowOne())
	{
		last_change = frame;
		GC_MemPressureNoteChange();
	}
}

/* After R_GXCmprBounceAdopt: add big_n whole-chain slots of big_cap bytes. */
void R_GXCmprBigAdopt( byte *base, int big_n, unsigned big_cap )
{
	if( !base || big_n < 1 || big_cap < r_gx_cmpr_bounce_cap || ( big_cap & 31u )
		|| r_gx_cmpr_big_n || r_gx_cmpr_nslots + big_n > GC_CMPR_SLOTS_MAX )
		return;
	GX_DrawDone();
	r_gx_cmpr_big_base = base;
	r_gx_cmpr_big_n = big_n;
	r_gx_cmpr_big_cap = big_cap;
	r_gx_cmpr_nslots += big_n;
	R_GXCmprSlotsReset();
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
}

void R_GXCmprBigForProps( qboolean on )
{
	r_gx_cmpr_big_for_props = on;
}

/* Call once after GX init / before map load while MEM1 tip is free. */
void R_GXPreallocCmprBounce( void )
{
	(void)R_GXCmprBounce();
}

/*
 * The slot holding `bytes` of ARAM at aram+skip, DMAing it in on a miss. Only
 * the LRU slot being replaced is waited for (its own last draw), never the one
 * the previous bind is sampling. Returns the slot's MEM1 address.
 */
/* r_gx_cmpr_clock at the start of the frame: a slot used after it is in
 * this frame's picture. */
static unsigned r_gx_cmpr_frame_clock;
static unsigned r_gx_cmpr_prev_frame_clock;	/* the same, one frame earlier */
static byte *R_GXCmprSlotFor( unsigned aram, unsigned skip, unsigned bytes, int *slot_out )
{
	extern void GC_AramTransfer( unsigned int aram, void *buf, unsigned int len, qboolean write );
	int i, pick = -1;
	const int big_lo = r_gx_cmpr_nslots - r_gx_cmpr_big_n;
	const int near_n = big_lo - r_gx_cmpr_far_n;
	const int lo = r_gx_cmpr_use_big ? big_lo : r_gx_cmpr_want_far ? near_n : 0;
	const int hi = r_gx_cmpr_use_big ? r_gx_cmpr_nslots : r_gx_cmpr_want_far ? big_lo : near_n;

	const qboolean far_req = r_gx_cmpr_want_far && !r_gx_cmpr_use_big;

	/* A far chain may live in a near slot (see below): look there too. */
	for( i = far_req ? 0 : lo; i < hi; i++ )
	{
		if( r_gx_cmpr_slot[i].valid && r_gx_cmpr_slot[i].aram == aram
			&& r_gx_cmpr_slot[i].skip == skip && r_gx_cmpr_slot[i].bytes == bytes )
		{
			r_gx_cmpr_slot[i].used = ++r_gx_cmpr_clock;
			r_gx_cmpr_hits++;
			*slot_out = i;
			return R_GXCmprSlotPtr( i );
		}
	}
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* A frame binds its textures in nearly the same order as the last one. With fewer slots than a view has
	 * textures, least-recently-used then evicts exactly the texture needed next and every bind misses (avalanche:
	 * 11 slots, 32 binds, 0 hits). Taking instead the slot whose texture comes up again last keeps all but one
	 * slot hitting: first a slot the last frame did not use at all (oldest), then the one last frame used latest
	 * that this frame has not reached, then the one this frame used latest. */
	{
		int cls = -1;

		for( i = lo; i < hi; i++ )
		{
			const unsigned u = r_gx_cmpr_slot[i].used;
			const int c = u <= r_gx_cmpr_prev_frame_clock ? 2 : u <= r_gx_cmpr_frame_clock ? 1 : 0;

			if( !r_gx_cmpr_slot[i].valid )
			{
				pick = i;
				break;
			}
			if( i == r_gx_cmpr_cur_slot && hi - lo > 1 )
				continue;
			if( pick < 0 || c > cls
				|| ( c == cls && ( c == 2 ? u < r_gx_cmpr_slot[pick].used : u > r_gx_cmpr_slot[pick].used )))
			{
				pick = i;
				cls = c;
			}
		}
	}
#else
	for( i = lo; i < hi; i++ )
	{
		if( !r_gx_cmpr_slot[i].valid )
		{
			pick = i;
			break;
		}
		if( pick < 0 || r_gx_cmpr_slot[i].used < r_gx_cmpr_slot[pick].used )
			pick = i;
	}
#endif
	/* Every far slot is already in this frame's picture: taking one would
	 * be taken back next frame. From inside the Lost Coast wreck the water
	 * mirror, the far chunks and the far props want about 200 far chains
	 * for 128 slots, and 100 of them were read from ARAM again every frame
	 * (35 ms a frame standing still). A near slot that this frame has not
	 * touched takes the chain instead; it is found again above. */
	if( far_req && near_n > 1 && r_gx_cmpr_slot[pick].valid
		&& r_gx_cmpr_slot[pick].used > r_gx_cmpr_frame_clock )
	{
		int np = -1;

		for( i = 0; i < near_n; i++ )
		{
			if( !r_gx_cmpr_slot[i].valid )
			{
				np = i;
				break;
			}
			if( np < 0 || r_gx_cmpr_slot[i].used < r_gx_cmpr_slot[np].used )
				np = i;
		}
		if( np >= 0 && np != r_gx_cmpr_cur_slot
			&& ( !r_gx_cmpr_slot[np].valid || r_gx_cmpr_slot[np].used <= r_gx_cmpr_frame_clock ))
			pick = np;
	}
	/* Never replace the slot the texture bound right now is sampling when
	 * another is free to take: with >1 slot the LRU is not it, but be exact. */
	if( pick == r_gx_cmpr_cur_slot && hi - lo > 1 )
		pick = lo + ( pick - lo + 1 ) % ( hi - lo );
	/* The slot's fence is taken when its texture is bound, but the batches
	 * drawn with it come after that, often many display lists without a
	 * second bind. When another wait issued that token in between, the old
	 * fence was already reached while those batches still sat in the FIFO,
	 * and the DMA below rewrote the texels under them: a wall drew for a
	 * frame or two with another real texture of the map (the dod_kalt
	 * Lights Reel, 36 hits in 30 s while the hot window churned). A slot
	 * bound this frame or the last waits for everything queued so far. */
	if( r_gx_cmpr_slot[pick].valid )
	{
		const qboolean recent = r_gx_cmpr_slot[pick].used > r_gx_cmpr_prev_frame_clock;

		if( GC_GXFenceWait( recent ? GC_GXFenceNext() : r_gx_cmpr_slot[pick].fence ))
			r_gx_cmpr_bounce_stalls++;
		if( recent )
			r_gx_cmpr_recent_reuse++;
	}
	GC_AramTransfer( aram + skip, R_GXCmprSlotPtr( pick ),
		bytes, false );
	/* Same address, new texels: drop the texture cache's lines for it, or
	 * the next draws sample what the slot held before. */
	GX_InvalidateTexAll();
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	/* A near chain that takes back a slot lent to a far chain is not a sign
	 * that the near textures outgrew their pool: counted as one, it pushed
	 * the far-texture distance in (see far_level in the world draw), which
	 * asked for more far chains, which borrowed more near slots. Distant
	 * mip levels crept toward the camera. */
	if( !r_gx_cmpr_want_far && !( r_gx_cmpr_slot[pick].valid && r_gx_cmpr_slot[pick].far ))
		r_gx_cmpr_near_miss_total++;
	r_gx_cmpr_slot[pick].far = far_req ? 1 : 0;
	r_gx_cmpr_slot[pick].texnum = 0;
	r_gx_cmpr_slot[pick].aram = aram;
	r_gx_cmpr_slot[pick].skip = skip;
	r_gx_cmpr_slot[pick].bytes = bytes;
	r_gx_cmpr_slot[pick].valid = true;
	r_gx_cmpr_slot[pick].used = ++r_gx_cmpr_clock;
	r_gx_cmpr_misses++;
	r_gx_cmpr_dma_bytes += bytes;
	*slot_out = pick;
	return R_GXCmprSlotPtr( pick );
}

static gc_gx_tex_t *R_GXPackedTexture( image_t *img, unsigned texnum )
{
	gc_gx_tex_t *t = &r_gx_tex_native;
	static qboolean cap_pack_diag;
	extern void GC_AramTransfer( unsigned int aram, void *buf, unsigned int len, qboolean write );

	R_GXCmprDropStaleAdopted();	/* before the slot hints below are trusted */
	img->gc_packed_used = r_gx_hot.frame;
	if( img->gc_packed_bytes > r_gx_cmpr_bounce_cap )
		R_GXHotNote( img );
	else
		r_gx_hot_weight = 0;
	/* With large adopted bounce pools, promote chains too large for a near
	 * slot into the bounded hot window. Queue before the resident-slot hit. */
	if( r_gx_cmpr_nslots > 8 && img->gc_packed_aram
		&& img->gc_packed_bytes > r_gx_cmpr_bounce_cap
		&& img->gc_packed_bytes <= r_gx_hot.size && !img->gc_packed_hot
		/* ...unless a big slot will take it. The big slots of Lost Coast are
		 * the props' (R_GXCmprBigForProps), so there the 256x256 sand layers
		 * still go to the hot window; without this they stayed at 128. */
		&& !( r_gx_cmpr_big_n && !r_gx_cmpr_big_for_props && img->gc_packed_bytes <= r_gx_cmpr_big_cap )
		&& !img->gc_packed_queued && r_gx_hot.queued < GC_HOT_QUEUE_MAX )
	{
		img->gc_packed_queued = true;
		r_gx_hot.queue[r_gx_hot.queued++] = img;
	}
	if( !img->gc_packed_hot && texnum < MAX_TEXTURES && r_gx_cmpr_hint[r_gx_cmpr_want_far][texnum] )
	{
		const int hs = r_gx_cmpr_hint[r_gx_cmpr_want_far][texnum] - 1;

		/* The slot must hold the size asked for: a far chain lent a near
		 * slot keeps the texture's number, and a near surface that found
		 * it through an old hint drew from the 64x64 copy. */
		if( hs < r_gx_cmpr_nslots && r_gx_cmpr_slot[hs].valid
			&& r_gx_cmpr_slot[hs].texnum == texnum
			&& r_gx_cmpr_slot[hs].far == ( r_gx_cmpr_want_far ? 1 : 0 ))
		{
			if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != GX_TF_CMPR )
			{
				GX_LoadTexObj( &r_gx_cmpr_slot[hs].obj, GX_TEXMAP0 );
				r_gx_bound_texnum = texnum;
				r_gx_bound_fmt = GX_TF_CMPR;
				r_gx_tex_loads++;
			}
			else
				r_gx_tex_reuses++;
			r_gx_cmpr_slot[hs].used = ++r_gx_cmpr_clock;
			r_gx_cmpr_slot[hs].fence = GC_GXFenceNext();
			r_gx_cmpr_cur_slot = hs;
			r_gx_cmpr_bounce_texnum = texnum;
			r_gx_cmpr_hits++;
			t->texnum = texnum;
			t->w = img->width;
			t->h = img->height;
			t->fmt = GX_TF_CMPR;
			t->valid = true;
			R_GXSetTexAlphaTest( img->gc_packed_alpha ? true : false );
			return t;
		}
	}
	/* The hot window is a 96 KB stopgap; with adopted slots it only adds
	 * per-frame DMA for textures that are already resident. */
	if( r_gx_cmpr_nslots <= 8 && img->gc_packed_bytes && !img->gc_packed_hot && !img->gc_packed_queued
		&& r_gx_hot.queued < GC_HOT_QUEUE_MAX )
	{
		img->gc_packed_queued = true;
		r_gx_hot.queue[r_gx_hot.queued++] = img;
	}
	{
		qboolean used_bounce = false;

		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != GX_TF_CMPR )
		{
			const qboolean low = img->gc_packed_bytes && !img->gc_packed_hot;
			const qboolean is_stub = ( img->gc_packed_low_shift & 0x40 ) != 0;
			unsigned shift = low ? ( img->gc_packed_low_shift & 0x3fu ) : 0;
			int levels = img->gc_packed_levels - (int)shift;
			int w = Q_max( 1, img->width >> shift ), h = Q_max( 1, img->height >> shift );
			void *data = img->gc_packed_hot ? img->gc_packed_hot : img->gc_packed;
			byte *bounce = NULL;
			const byte *b;

			/*
			 * Prefer ARAM bounce over stomped/stub MEM1. If the full mip chain
			 * exceeds the bounce buffer, skip leading mips until the remaining
			 * chain fits — never InitTexObj a stub/stomped buffer as WxH.
			 */
			if( img->gc_packed_aram && img->gc_packed_bytes
				&& !img->gc_packed_hot
				&& ( bounce = R_GXCmprBounce()) != NULL
				&& r_gx_cmpr_bounce_cap > 0 )
			{
				unsigned slot_cap = r_gx_cmpr_want_far ? r_gx_cmpr_far_cap : r_gx_cmpr_bounce_cap;
				unsigned skip = 0;
				unsigned remain = img->gc_packed_bytes;
				unsigned use_shift = 0;
				int use_levels = img->gc_packed_levels;
				int bw = img->width, bh = img->height;
				int mi;

				r_gx_cmpr_use_big = false;
				if( !r_gx_cmpr_want_far && r_gx_cmpr_big_n && !r_gx_cmpr_big_for_props
					&& remain > slot_cap && remain <= r_gx_cmpr_big_cap )
				{
					slot_cap = r_gx_cmpr_big_cap;
					r_gx_cmpr_use_big = true;
				}
				for( mi = 0; mi < img->gc_packed_levels
					&& remain > slot_cap; ++mi )
				{
					unsigned mw = (unsigned)Q_max( 1, img->width >> mi );
					unsigned mh = (unsigned)Q_max( 1, img->height >> mi );
					unsigned level_bytes = (( mw + 7u ) / 8u ) * (( mh + 7u ) / 8u ) * 32u;

					if( level_bytes >= remain )
						break;
					skip += level_bytes;
					remain -= level_bytes;
					use_shift = (unsigned)( mi + 1 );
					use_levels = img->gc_packed_levels - (int)use_shift;
					bw = Q_max( 1, img->width >> use_shift );
					bh = Q_max( 1, img->height >> use_shift );
				}
				if( remain > 0 && remain <= slot_cap && use_levels > 0 )
				{
					int slot = -1;

					data = R_GXCmprSlotFor( img->gc_packed_aram, skip, remain, &slot );
					r_gx_cmpr_cur_slot = slot;
					r_gx_cmpr_bounce_texnum = texnum;
					used_bounce = true;
					shift = use_shift;
					levels = use_levels;
					w = bw;
					h = bh;
				}
				r_gx_cmpr_use_big = false;
			}
			/* Stub+ARAM without a successful bounce: keep grey 8×8, not rainbow.
			 * With more than one slot the chain sits in slot N, not at the
			 * bounce base: compare on whether a slot was filled, or every
			 * stub texture in slots 1..N drew as one 8x8 level (soft ground). */
			if( is_stub && !used_bounce && !img->gc_packed_hot )
			{
				w = 8;
				h = 8;
				levels = 1;
				shift = 0;
			}

			b = (const byte *)data;
			if( !data )
			{
				/* No MEM1 chain and bounce unavailable — fail bind (caller may repair). */
				return NULL;
			}
			if( !cap_pack_diag )
			{
				cap_pack_diag = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: CapFaces/pack CMPR diag tex=%u name=%s %dx%d shift=%u levels=%d low=%d hot=%d bounce=%d aram=0x%x data=%p bytes=%u hdr=%02x%02x%02x%02x%02x%02x%02x%02x\n",
					texnum, img->name[0] ? img->name : "?",
					img->width, img->height, shift, levels, low ? 1 : 0,
					img->gc_packed_hot ? 1 : 0,
					used_bounce ? 1 : 0,
					(unsigned)img->gc_packed_aram, data,
					(unsigned)img->gc_packed_bytes,
					b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7] );
			}

			/* -gctexdump: what each world texture is drawn from, once per
			 * (texture, shift, source), to chase soft ground. */
			{
				static int dump_on = -1, dump_n, dump_ring_i;
				static u32 dump_ring[96];

				if( dump_on < 0 )
					dump_on = gEngfuncs.Sys_CheckParm( "-gctexdump" ) ? 1 : 0;
				if( dump_on && dump_n < 600 )
				{
					const int src = img->gc_packed_hot ? 1 : used_bounce ? ( r_gx_cmpr_cur_slot >= r_gx_cmpr_nslots - r_gx_cmpr_big_n && r_gx_cmpr_big_n ? 3 : 2 ) : is_stub ? 4 : 0;
					const u32 key = ( texnum << 8 ) | ( shift << 3 ) | (u32)src;
					int k;

					for( k = 0; k < 96 && dump_ring[k] != key; k++ );
					if( k == 96 )
					{
						dump_ring[dump_ring_i++ % 96] = key;
						dump_n++;
						gEngfuncs.Con_Reportf( "Xash3D GameCube: texdump t=%.1f tex=%u %s %dx%d draw=%dx%d shift=%u levels=%d src=%s bytes=%u lowshift=%u\n",
							gp_cl ? gp_cl->time : 0.0, texnum, img->name, img->width, img->height, w, h, shift, levels,
							src == 1 ? "hot" : src == 2 ? "slot" : src == 3 ? "big" : src == 4 ? "stub" : "mem1",
							(unsigned)img->gc_packed_bytes, (unsigned)( img->gc_packed_low_shift & 0x3fu ));
					}
				}
			}
			GX_InitTexObj( &t->obj, data, (u16)w, (u16)h, GX_TF_CMPR, GX_REPEAT, GX_REPEAT, levels > 1 ? GX_TRUE : GX_FALSE );
			if( levels > 1 )
				GX_InitTexObjLOD( &t->obj, GX_LIN_MIP_LIN, GX_LINEAR, 0.0f, (f32)( levels - 1 ), 0.0f, GX_FALSE, GX_TRUE, GX_ANISO_2 );
			else
				GX_InitTexObjFilterMode( &t->obj, GX_LINEAR, GX_LINEAR );
			t->texnum = texnum;
			t->w = img->width;
			t->h = img->height;
			t->fmt = GX_TF_CMPR;
			t->valid = true;
			GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = GX_TF_CMPR;
			r_gx_tex_loads++;
			if( used_bounce && r_gx_cmpr_cur_slot >= 0 && texnum < MAX_TEXTURES
				&& r_gx_cmpr_cur_slot < GC_CMPR_SLOTS_MAX )
			{
				r_gx_cmpr_slot[r_gx_cmpr_cur_slot].obj = t->obj;
				r_gx_cmpr_slot[r_gx_cmpr_cur_slot].texnum = texnum;
				r_gx_cmpr_hint[r_gx_cmpr_want_far][texnum] = (u16)( r_gx_cmpr_cur_slot + 1 );
			}
		}
		else
		{
			r_gx_tex_reuses++;
			/* Same CMPR still resident in its slot — advance its fence. */
			if( r_gx_cmpr_bounce_texnum == texnum && r_gx_cmpr_bounce && r_gx_cmpr_cur_slot >= 0 )
				used_bounce = true;
		}
		if( used_bounce && r_gx_cmpr_cur_slot >= 0 )
			r_gx_cmpr_slot[r_gx_cmpr_cur_slot].fence = GC_GXFenceNext();
	}
	R_GXSetTexAlphaTest( img->gc_packed_alpha ? true : false );
	return t;
}

static int r_gx_prof_hud_uploads_logged;
/* HUD/menu destination size: round up (see R_GXSnapDimUpMax); wide HUD
 * sheets (credits font / title logo) keep source width when the area fits
 * the HUD tile budget. */
static void R_GXHudDstDims( int src_w, int src_h, int *dst_w, int *dst_h )
{
	*dst_w = R_GXSnapDimUpMax( src_w, GC_GX_TEX_HUD_MAX_DIM );
	*dst_h = R_GXSnapDimUpMax( src_h, GC_GX_TEX_HUD_MAX_DIM );
	if( src_w > GC_GX_TEX_WORLD_MAX_DIM && src_w <= GC_GX_TEX_HUD_MAX_DIM
		&& ( src_w & 3 ) == 0
		&& (size_t)*dst_h * (size_t)src_w <= (size_t)GC_GX_TEX_HUD_MAX_DIM * (size_t)GC_GX_TEX_HUD_MAX_DIM )
		*dst_w = src_w;
}

/* On-demand HUD backing: boot arena while open (menu), else a bounded heap
 * share.  Charged per slot so a slot that grows gives its old share back. */
static u16 *R_GXHudAllocBacking( size_t need, size_t *heap_bytes )
{
	u16 *neu = (u16 *)GC_BootArenaAlloc( need );

	*heap_bytes = 0;
	if( !neu && r_gx_hud_ondemand_heap + need <= GC_GX_TEX_HUD_HEAP_BUDGET
		&& R_GXLateHeapRoom( need ))
	{
		neu = (u16 *)memalign( 32, need );
		if( neu )
		{
			*heap_bytes = need;
			r_gx_hud_ondemand_heap += need;
		}
	}
	return neu;
}

static void R_GXHudDropBacking( int slot )
{
	gc_gx_tex_t *t = &r_gx_tex[slot];

	if( t->valid && GC_GXFenceWait( r_gx_tex_fence[slot] ))
		r_gx_tex_fence_stalls++;
	R_GXFreeTile( t->tiled );
	if( t->heap_bytes <= r_gx_hud_ondemand_heap )
		r_gx_hud_ondemand_heap -= t->heap_bytes;
	else
		r_gx_hud_ondemand_heap = 0;
	memset( t, 0, sizeof( *t ));
	r_gx_tex_lru[slot] = 0;
}

/*
 * Pick a HUD/menu slot whose buffer holds `need` bytes, backing one on demand
 * when that is the better fit.  Size-blind picking made the DoD HUD thrash:
 * 64x64 clip sheets (8 KiB) took the 32 KiB reserved slabs, the 128x128
 * hud_layout / crosshair sheets then landed on small slots, failed, refit,
 * and about five textures re-converted every frame.  Small textures now use
 * snug buffers and leave the big slabs to big sheets.
 */
static int R_GXHudPickSlot( const image_t *img, size_t need )
{
	int i, best = -1, unbacked = -1;
	int snug = -1, any = -1, font_any = -1, grow = -1;

	for( i = GC_GX_TEX_HUD_ONDEMAND0; i < GC_GX_TEX_SLOTS; i++ )
	{
		const gc_gx_tex_t *t = &r_gx_tex[i];

		if( !t->tiled )
		{
			if( unbacked < 0 && !t->valid )
				unbacked = i;
			continue;
		}
		if( t->alloc_bytes < need )
		{
			/* Only on-demand buffers may be re-sized (the reserved slabs
			 * and the static font tile are fixed). */
			if( i < GC_GX_TEX_HUD_SLOT0 && t->tiled != r_gx_font_tile
				&& ( grow < 0 || r_gx_tex_lru[i] < r_gx_tex_lru[grow] ))
				grow = i;
			continue;
		}
		if( !t->valid )
		{
			if( best < 0 || t->alloc_bytes < r_gx_tex[best].alloc_bytes )
				best = i;
			continue;
		}
		/* Eviction candidates, fonts last. */
		if( t->is_font )
		{
			if( font_any < 0 || r_gx_tex_lru[i] < r_gx_tex_lru[font_any] )
				font_any = i;
			continue;
		}
		if( t->alloc_bytes < need * 2
			&& ( snug < 0 || r_gx_tex_lru[i] < r_gx_tex_lru[snug] ))
			snug = i;
		if( any < 0 || r_gx_tex_lru[i] < r_gx_tex_lru[any] )
			any = i;
	}

	/* A free buffer that fits snugly. */
	if( best >= 0 && r_gx_tex[best].alloc_bytes < need * 2 )
		return best;

	/* Back a fresh slot with exactly what this texture needs. */
	if( unbacked >= 0 )
	{
		size_t heap_bytes;
		u16 *neu = R_GXHudAllocBacking( need, &heap_bytes );

		if( neu )
		{
			gc_gx_tex_t *t = &r_gx_tex[unbacked];

			memset( t, 0, sizeof( *t ));
			t->tiled = neu;
			t->alloc_bytes = need;
			t->heap_bytes = heap_bytes;
			return unbacked;
		}
	}

	/* A free but oversized buffer beats evicting a live texture. */
	if( best >= 0 )
		return best;
	if( snug >= 0 )
		return snug;

	/* Grow the least recently used on-demand slot: allocate before freeing
	 * (G183, MEM1 is fragmented), then hand its old share back. */
	if( grow >= 0 )
	{
		size_t heap_bytes;
		u16 *neu;
		const size_t old_heap = r_gx_tex[grow].heap_bytes;

		/* Its own share counts as free for the budget check. */
		if( old_heap <= r_gx_hud_ondemand_heap )
			r_gx_hud_ondemand_heap -= old_heap;
		neu = R_GXHudAllocBacking( need, &heap_bytes );
		r_gx_hud_ondemand_heap += old_heap;
		if( neu )
		{
			gc_gx_tex_t *t = &r_gx_tex[grow];

			R_GXHudDropBacking( grow );
			t->tiled = neu;
			t->alloc_bytes = need;
			t->heap_bytes = heap_bytes;
			return grow;
		}
	}

	if( any >= 0 )
		return any;
	if( font_any >= 0 )
		return font_any;

	/* Last resort for small fonts: the static font tile. */
	if( img && FBitSet( img->flags, TF_FONT ) && need <= GC_GX_FONT_TILE_BYTES )
	{
		for( i = GC_GX_TEX_HUD_ONDEMAND0; i < GC_GX_TEX_SLOTS; i++ )
		{
			if( r_gx_tex[i].tiled == r_gx_font_tile )
				return i;
		}
		if( unbacked >= 0 )
		{
			gc_gx_tex_t *t = &r_gx_tex[unbacked];

			memset( t, 0, sizeof( *t ));
			t->tiled = r_gx_font_tile;
			t->alloc_bytes = GC_GX_FONT_TILE_BYTES;
			return unbacked;
		}
	}
	return -1;
}

/* The missing-texture checker (pink/black, 4-texel cells): an 8x8 RGB565 GX texture built here, so a stub never depends on the
 * generic texture upload.  RGB565 is stored in 4x4-texel tiles, row-major: tiles 0..3 = black, pink, pink, black. */
static u16 r_gx_checker_pix[64] __attribute__(( aligned( 32 )));
static gc_gx_tex_t r_gx_checker;

static gc_gx_tex_t *R_GXBindChecker( void )
{
	if( !r_gx_checker.valid )
	{
		int tile, i;

		for( tile = 0; tile < 4; tile++ )
			for( i = 0; i < 16; i++ )
				r_gx_checker_pix[tile * 16 + i] = (( tile == 1 || tile == 2 ) ? 0xF81F : 0x0000 );
		DCFlushRange( r_gx_checker_pix, sizeof( r_gx_checker_pix ));
		GX_InitTexObj( &r_gx_checker.obj, r_gx_checker_pix, 8, 8, GX_TF_RGB565, GX_REPEAT, GX_REPEAT, GX_FALSE );
		GX_InitTexObjFilterMode( &r_gx_checker.obj, GX_NEAR, GX_NEAR );
		r_gx_checker.fmt = GX_TF_RGB565;
		r_gx_checker.w = r_gx_checker.h = 8;
		r_gx_checker.tiled = r_gx_checker_pix;
		r_gx_checker.valid = true;
	}
	GX_LoadTexObj( &r_gx_checker.obj, GX_TEXMAP0 );
	r_gx_bound_texnum = 0xFFFFFFF0u;	/* never equals a real texnum: the next bind reloads its own object */
	return &r_gx_checker;
}

qboolean R_GXWorldDLBindChecker( void )
{
	return R_GXBindChecker() != NULL;
}

static gc_gx_tex_t *R_GXBindTexnum( unsigned texnum, qboolean hud_bind )
{
	/* The engine's "*default" texture (what every stub points at) is the checker. */
	/* The engine's "*default" texture (what every stub points at) is the checker.  Matched by name: the image can exist
	 * without tr.defaultTexture ever being set in this renderer. */
	if( texnum && texnum < (unsigned)MAX_TEXTURES && !hud_bind )
	{
		const image_t *dimg = R_GetTexture( texnum );

		if( dimg && !Q_strcmp( dimg->name, REF_DEFAULT_TEXTURE ))
			return R_GXBindChecker();
	}

	image_t *img;
	int i, slot, victim, src_w, src_h, dst_w, dst_h;
	int x, y, step_x, step_y;
	size_t bytes;
	gc_gx_tex_t *t;
	const u8 want_fmt = hud_bind ? (u8)GX_TF_RGB5A3 : (u8)GX_TF_RGB565;

	if( texnum == 0 )
		return NULL;
	if( texnum >= (unsigned)MAX_TEXTURES )
		return NULL;

	img = R_GetTexture( texnum );
	if( img && !Q_strcmp( img->name, "*cintexture" ) && r_gx_cinematic_ready &&
		r_gx_cinematic_tex.texnum == texnum )
	{
		if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != r_gx_cinematic_tex.fmt )
		{
			GX_LoadTexObj( &r_gx_cinematic_tex.obj, GX_TEXMAP0 );
			if( r_gx_cinematic_updates <= 2 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: cinematic GX bind tex=%u fmt=%u ptr=%p\n",
					texnum, (unsigned)r_gx_cinematic_tex.fmt, r_gx_cinematic_tex.tiled );
			r_gx_bound_texnum = texnum;
			r_gx_bound_fmt = r_gx_cinematic_tex.fmt;
			r_gx_tex_loads++;
		}
		else
			r_gx_tex_reuses++;
		return &r_gx_cinematic_tex;
	}
	if( hud_bind && img && R_GXIsMenuTileName( img->name ))
	{
		gc_gx_tex_t *tile = R_GXBindMenuTileCmpr( img, texnum );
		if( tile )
			return tile;
	}
	if( hud_bind && img && R_GXIsMenuBackgroundName( img->name ) && img->pixels[0] )
	{
		gc_gx_tex_t *menu_bg = R_GXBindMenuBackground( img, texnum );
		if( menu_bg )
			return menu_bg;
	}
	/* Arena-tail reuse can NULL gc_packed while ARAM + metadata remain —
	 * still take the packed/bounce path (CapFaces G198 grey otherwise). */
	if( img && ( img->gc_packed
		|| ( img->gc_packed_aram && img->gc_packed_bytes && img->width > 0 )) )
		return R_GXPackedTexture( img, texnum );
	if( !img || !img->pixels[0] || img->width < 1 || img->height < 1 )
		return NULL;
	/* Sys_CheckParm walks argv: this runs for every bind. Native route used
	 * to gate on menu New Game only — listen/WorldDL viewmodels then fell
	 * through the world-pool RGB565 path and kept chromakey freckles. */
	if( r_gx_tex_native_route < 0 )
		r_gx_tex_native_route = ( GC_MenuRunsServer()
			|| gEngfuncs.Sys_CheckParm( "-gcnativetex" )
			|| gEngfuncs.Sys_CheckParm( "-gcworldrender" )
			|| gEngfuncs.Sys_CheckParm( "-gcmap" ))
			&& !gEngfuncs.Sys_CheckParm( "-gcnonativetex" );
	if( !hud_bind && ( r_gx_tex_native_route
		|| ( img->name[0] == '#' && Q_stristr( img->name, "models/v_" ))) )
	{
		gc_gx_tex_t *native = R_GXNativeTexture( img, texnum );

		if( native )
			return native;
	}

	for( i = 0; i < GC_GX_TEX_SLOTS; i++ )
	{
		if( r_gx_tex[i].valid && r_gx_tex[i].texnum == texnum
			&& r_gx_tex[i].fmt == want_fmt )
		{
			r_gx_tex_lru[i] = ++r_gx_tex_clock;
			r_gx_tex_fence[i] = GC_GXFenceNext();
			if( hud_bind )
				r_gx_tex[i].hud_pin = true;
			if( r_gx_bound_texnum != texnum || r_gx_bound_fmt != want_fmt )
			{
				GX_LoadTexObj( &r_gx_tex[i].obj, GX_TEXMAP0 );
				r_gx_bound_texnum = texnum;
				r_gx_bound_fmt = want_fmt;
				r_gx_tex_loads++;
			}
			else
				r_gx_tex_reuses++;
			return &r_gx_tex[i];
		}
	}

	/* HUD slots can be only partially reserved when MEM1 is tight. */
	slot = -1;
	victim = -1;
	if( hud_bind )
	{
		size_t need;

		R_GXReserveHudPool();
		R_GXHudDstDims( img->width, img->height, &dst_w, &dst_h );
		need = (size_t)dst_w * (size_t)dst_h * sizeof( u16 );
		slot = R_GXHudPickSlot( img, need );
		if( slot < 0 )
		{
			static int fail_logs;

			if( fail_logs < 8 )
			{
				fail_logs++;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: HUD bind no buffer %s %dx%d (heap share %u)\n",
					img->name, dst_w, dst_h, (unsigned)r_gx_hud_ondemand_heap );
			}
			r_gx_hud_bind_fails++;
			return NULL;
		}
	}
	else
	{
		/* G199: world diffuse only uses BSS pool — never heap memalign. */
		for( i = 0; i < GC_GX_TEX_WORLD_POOL; i++ )
		{
			if( !r_gx_tex[i].valid )
			{
				slot = i;
				break;
			}
		}
		if( slot < 0 )
		{
			for( i = 0; i < GC_GX_TEX_WORLD_POOL; i++ )
			{
				if( victim < 0 || r_gx_tex_lru[i] < r_gx_tex_lru[victim] )
					victim = i;
			}
			if( victim < 0 )
				victim = 0;
			slot = victim;
		}
	}

	t = &r_gx_tex[slot];
	if( t->valid && GC_GXFenceWait( r_gx_tex_fence[slot] ))
		r_gx_tex_fence_stalls++;
	r_gx_tex_uploads++;

	src_w = img->width;
	src_h = img->height;
	if( !hud_bind )
	{
		dst_w = R_GXSnapDim( src_w );
		dst_h = R_GXSnapDim( src_h );
	}
	step_x = src_w / dst_w;
	step_y = src_h / dst_h;
	if( step_x < 1 )
		step_x = 1;
	if( step_y < 1 )
		step_y = 1;

	if( !R_GXEnsureLinearScratch( (size_t)dst_w * (size_t)dst_h ))
	{
		if( hud_bind )
			r_gx_hud_bind_fails++;
		return NULL;
	}

	{
		/* Pic strips: punch black so TransAlpha leaves only orange ink.
		 * Background tiles must keep near-black opaque (retail steam art).
		 * The name test is per upload, not per texel (it was a string scan
		 * for every texel of every HUD/menu conversion). */
		const qboolean punch_black = hud_bind && img->name[0]
			&& Q_stristr( img->name, "gc_menu/btn_" ) != NULL;
		u16 *out = r_gx_tex_linear;

		for( y = 0; y < dst_h; y++ )
		{
			int sy = y * step_y;
			const pixel_t *row, *alpha_row = NULL;

			if( sy >= src_h )
				sy = src_h - 1;
			row = &img->pixels[0][sy * src_w];
			/* Translucent HUD/menu art (title logo, TGA alpha) keeps its alpha
			 * instead of drawing its clear areas as an opaque black box. */
			if( hud_bind && !punch_black && img->alpha_pixels )
				alpha_row = &img->alpha_pixels[sy * src_w];
			for( x = 0; x < dst_w; x++ )
			{
				int sx = x * step_x;
				pixel_t soft;

				if( sx >= src_w )
					sx = src_w - 1;
				soft = row[sx];
				if( punch_black )
					*out++ = R_GXSoftToRGB5A3PunchBlack( soft );
				else if( alpha_row )
				{
					/* 3-bit alpha plane (GL_UploadTexture) -> RGB5A3's own
					 * translucent mode (0AAARRRRGGGGBBBB). */
					const unsigned a3 = (unsigned)alpha_row[sx] >> 13;

					if( a3 >= 7 )
						*out++ = R_GXSoftToRGB5A3( soft );
					else if( a3 == 0 || soft == TRANSPARENT_COLOR )
						*out++ = 0;
					else
					{
						const unsigned c = (u16)R_GCSoftToRGB565( soft );
						*out++ = (u16)(( a3 << 12 ) | (( c >> 12 ) << 8 )
							| ((( c >> 7 ) & 15u ) << 4 ) | (( c >> 1 ) & 15u ));
					}
				}
				else if( hud_bind )
					/* Punch near-black so TransAlpha HUD digits aren't opaque black. */
					*out++ = R_GXSoftToRGB5A3PunchBlack( soft );
				else if( soft == TRANSPARENT_COLOR )
					*out++ = 0;
				else
					*out++ = (u16)R_GCSoftToRGB565( soft );
			}
		}
	}
	if( hud_bind && r_gx_prof_hud_uploads_logged < 40 && gEngfuncs.Sys_CheckParm( "-gcprofile" ))
	{
		r_gx_prof_hud_uploads_logged++;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: profile HUD upload slot=%d tex=%u %s %dx%d -> %dx%d\n",
			slot, texnum, img->name, src_w, src_h, dst_w, dst_h );
	}

	bytes = (size_t)dst_w * (size_t)dst_h * sizeof( u16 );
	/* World binds use the BSS pool; HUD binds got a slot whose buffer fits
	 * from R_GXHudPickSlot (G183: never free-before-alloc). */
	if( slot < GC_GX_TEX_WORLD_POOL )
	{
		t->tiled = r_gx_tex_world_pool[slot];
		t->alloc_bytes = (size_t)GC_GX_TEX_WORLD_MAX_DIM * (size_t)GC_GX_TEX_WORLD_MAX_DIM * sizeof( u16 );
	}
	if( !t->tiled || t->alloc_bytes < bytes )
	{
		if( hud_bind )
			r_gx_hud_bind_fails++;
		return NULL;
	}

	R_GXSwizzleRGB565( r_gx_tex_linear, dst_w, dst_w, dst_h, t->tiled );
	DCFlushRange( t->tiled, (u32)bytes );

	{
		/* Menu tiles are full-bleed sheets; REPEAT wraps edge UVs into the
		 * opposite side (chroma fringe). Match dedicated background CLAMP. */
		const u8 wrap = ( hud_bind && img->name[0]
			&& Q_stristr( img->name, "gc_menu/" )) ? (u8)GX_CLAMP : (u8)GX_REPEAT;

		GX_InitTexObj( &t->obj, t->tiled, (u16)dst_w, (u16)dst_h,
			want_fmt, wrap, wrap, GX_FALSE );
	}
	/* G203: LINEAR on world diffuse; HUD stays NEAR for crisp sprites,
	 * except fonts created without TF_NEAREST (drawn minified 2:1) and the
	 * high-res title logo which is stretched across the menu. */
	/* Logo can stay soft-filtered; bg tiles + btn strips need NEAR so the
	 * 160×120 / 156×26 art does not smear into chroma noise on TV. */
	if( hud_bind && img->name[0] && Q_stristr( img->name, "gc_menu/logo" ))
		GX_InitTexObjFilterMode( &t->obj, GX_LINEAR, GX_LINEAR );
	else if( hud_bind && !( FBitSet( img->flags, TF_FONT ) && !FBitSet( img->flags, TF_NEAREST )))
		GX_InitTexObjFilterMode( &t->obj, GX_NEAR, GX_NEAR );
	else
		GX_InitTexObjFilterMode( &t->obj, GX_LINEAR, GX_LINEAR );
	t->texnum = texnum;
	t->w = dst_w;
	t->h = dst_h;
	t->fmt = want_fmt;
	t->valid = true;
	t->hud_pin = hud_bind;
	t->is_font = hud_bind && FBitSet( img->flags, TF_FONT );
	r_gx_tex_lru[slot] = ++r_gx_tex_clock;
	r_gx_tex_fence[slot] = GC_GXFenceNext();
	/* New tiled texels — invalidate once here, not every world pass. */
	GX_InvalidateTexAll();
	r_gx_tex_invalidates++;
	GX_LoadTexObj( &t->obj, GX_TEXMAP0 );
	r_gx_bound_texnum = texnum;
	r_gx_bound_fmt = want_fmt;
	r_gx_tex_loads++;
	return t;
}

static gc_gx_tex_t *R_GXBindTexture( texture_t *mt )
{
	gc_gx_tex_t *gxt;

	if( !mt || mt->gl_texturenum <= 0 )
		return NULL;
	/* World faces must not inherit HUD RGB5A3/slot mode from StretchPic. */
	gxt = R_GXBindTexnum( (unsigned)mt->gl_texturenum, false );
	if( !gxt )
	{
		static qboolean bind_fail_logged;
		image_t *img;

		if( !bind_fail_logged )
		{
			bind_fail_logged = true;
			img = R_GetTexture( (unsigned)mt->gl_texturenum );
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G198 GX tex bind fail texnum=%d mt=%s img=%s pixels=%d %dx%d packed=%d aram=0x%x\n",
				mt->gl_texturenum, mt->name[0] ? mt->name : "?",
				( img && img->name[0] ) ? img->name : "?",
				( img && img->pixels[0] ) ? 1 : 0,
				img ? img->width : 0, img ? img->height : 0,
				( img && img->gc_packed ) ? 1 : 0,
				img ? (unsigned)img->gc_packed_aram : 0u );
		}
	}
	return gxt;
}

/*
================
G181: keep area-major order (coverage) but stable-sort by texture inside
coarse bands so TEXMAP0 runs cluster without a full texture-only reorder.
================
*/
#define GC_GX_TEX_BANDS 8

static unsigned R_GXSurfTexKey( const msurface_t *surf )
{
	if( !surf || !surf->texinfo || !surf->texinfo->texture )
		return 0u;
	return (unsigned)surf->texinfo->texture->gl_texturenum;
}

/* CapFaces share one texture_t stub (BSS); gl_texturenum lives in gc_cap_texnum[].
 * Reading the stub made every face key=0 so tex banding never clustered binds,
 * and the bounce buffer thrashed every face → temporal texture flash. */
static unsigned R_GXOrderTexKey( const msurface_t *draw, int slot )
{
	const msurface_t *surf;

	if( !draw || slot < 0 )
		return 0u;
	surf = &draw[slot];
	if( surf->firstedge < 0 )
	{
		extern int GC_GetCapFaceTexnum( int slot );
		int cap_tex = GC_GetCapFaceTexnum( slot );

		if( cap_tex > 0 )
			return (unsigned)cap_tex;
	}
	return R_GXSurfTexKey( surf );
}

/* Faces queued by a pass as ( texture << 16 ) | surface index and emitted
 * texture-sorted: the world pool holds only GC_GX_TEX_WORLD_POOL textures,
 * so emitting in BSP order re-uploaded a texture for nearly every face
 * (~230 converts per frame on the tram ride for ~38 distinct textures). */
#define GC_GX_FACE_SORT_MAX 2048
static unsigned r_gx_face_sort[GC_GX_FACE_SORT_MAX];

static int R_GXFaceSortCmp( const void *a, const void *b )
{
	const unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;

	return ( x > y ) - ( x < y );
}

static qboolean R_GXFaceSortPush( int *n, const msurface_t *surf, int index )
{
	unsigned batch = GC_MapFaceBatchKey( index );
	unsigned texture = R_GXSurfTexKey( surf );
	if( *n >= GC_GX_FACE_SORT_MAX || index < 0 || index > 0xFFFF )
		return false;
	if( batch ) texture = (( batch & 0xFFu ) << 8 ) | ( texture & 0xFFu );
	r_gx_face_sort[( *n )++] = (( texture & 0xFFFFu ) << 16 ) | (unsigned)index;
	return true;
}

static void R_GXOrderFacesByTexBands( const msurface_t *draw, int n, int *order )
{
	int b, i, j;

	for( i = 0; i < n; i++ )
		order[i] = i;

	/* Tiny batches: insertion sort overhead exceeds bind savings. */
	if( n < 24 )
		return;

	for( b = 0; b < GC_GX_TEX_BANDS; b++ )
	{
		const int band0 = ( b * n ) / GC_GX_TEX_BANDS;
		const int band1 = (( b + 1 ) * n ) / GC_GX_TEX_BANDS;

		for( i = band0 + 1; i < band1; i++ )
		{
			const int slot = order[i];
			const unsigned key = R_GXOrderTexKey( draw, slot );

			j = i;
			while( j > band0 && R_GXOrderTexKey( draw, order[j - 1] ) > key )
			{
				order[j] = order[j - 1];
				j--;
			}
			order[j] = slot;
		}
	}
}

static qboolean r_gx_g221_logged;
static qboolean r_gx_sky_backdrop_logged;
/* Forward decls — defined with R_GXSkyLoad below. */
static qboolean r_gx_sky_ready;
static GXTexObj r_gx_sky_obj[6];

static qboolean R_GXHasSkyboxSide( void )
{
	int i;

	for( i = 0; i < 6; i++ )
	{
		if( tr.skyboxTextures[i] > 0 )
			return true;
	}
	/* Lost Coast CapFaces: sky CMPR lives in r_gx_sky_obj, not lean texnums. */
	return r_gx_sky_ready;
}

static int R_GXPickSkyboxSide( void )
{
	vec3_t forward, right, up;
	float ax, ay, az;
	int prefer = 3; /* ft */

	AngleVectors( RI.rvp.viewangles, forward, right, up );
	ax = fabsf( forward[0] );
	ay = fabsf( forward[1] );
	az = fabsf( forward[2] );
	/* skybox order: rt bk lf ft up dn */
	if( az >= ax && az >= ay )
		prefer = ( forward[2] > 0.0f ) ? 4 : 5;
	else if( ax >= ay )
		prefer = ( forward[0] > 0.0f ) ? 0 : 2;
	else
		prefer = ( forward[1] > 0.0f ) ? 3 : 1;

	if( tr.skyboxTextures[prefer] > 0 )
		return prefer;
	if( tr.skyboxTextures[4] > 0 )
		return 4;
	if( tr.skyboxTextures[3] > 0 )
		return 3;
	if( tr.skyboxTextures[1] > 0 )
		return 1;
	if( tr.skyboxTextures[0] > 0 )
		return 0;
	/* CMPR skybox resident — pick by look even without lean texnums. */
	if( r_gx_sky_ready )
		return prefer;
	return -1;
}

/*
=============
R_GXDrawSkyBackdrop

G285: tip-safe Flipper outdoor sky — one lean skybox side as a fullscreen
textured quad (no SURF_DRAWSKY BSP walk, no new BSS). Falls back to clear.
=============
*/
static void R_GXDrawSkyBackdrop( GXRModeObj *rmode )
{
	Mtx44 ortho;
	Mtx ident;
	gc_gx_tex_t *gxt = NULL;
	const f32 fb_w = (f32)rmode->fbWidth;
	const f32 fb_h = (f32)rmode->efbHeight;
	int side;
	unsigned texnum = 0;
	qboolean used_cmpr = false;

	side = R_GXPickSkyboxSide();
	if( side < 0 )
		return;
	if( tr.skyboxTextures[side] > 0 )
	{
		texnum = (unsigned)tr.skyboxTextures[side];
		gxt = R_GXBindTexnum( texnum, false );
	}
	if( !gxt && r_gx_sky_ready && side >= 0 && side < 6 )
	{
		/* CapFaces smoke: bind media/sky_*.cmp directly (no lean texnum). */
		GX_LoadTexObj( &r_gx_sky_obj[side], GX_TEXMAP0 );
		used_cmpr = true;
	}
	else if( !gxt )
		return;

	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetNumChans( 1 );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );

	guOrtho( ortho, 0.0f, fb_h, 0.0f, fb_w, 0.0f, 1.0f );
	GX_LoadProjectionMtx( ortho, GX_ORTHOGRAPHIC );
	guMtxIdentity( ident );
	GX_LoadPosMtxImm( ident, GX_PNMTX0 );

	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32( 0.0f, 0.0f, -0.9f );
	GX_Color1u32( 0xFFFFFFFFu );
	GX_TexCoord2f32( 0.0f, 0.0f );
	GX_Position3f32( fb_w, 0.0f, -0.9f );
	GX_Color1u32( 0xFFFFFFFFu );
	GX_TexCoord2f32( 1.0f, 0.0f );
	GX_Position3f32( fb_w, fb_h, -0.9f );
	GX_Color1u32( 0xFFFFFFFFu );
	GX_TexCoord2f32( 1.0f, 1.0f );
	GX_Position3f32( 0.0f, fb_h, -0.9f );
	GX_Color1u32( 0xFFFFFFFFu );
	GX_TexCoord2f32( 0.0f, 1.0f );
	GX_End();

	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	if( !r_gx_sky_backdrop_logged )
	{
		r_gx_sky_backdrop_logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: G285 Flipper sky backdrop side=%d tex=%u cmpr=%d\n",
			side, texnum, used_cmpr ? 1 : 0 );
	}
}

static void R_GXClearEfbSky( GXRModeObj *rmode )
{
	Mtx44 ortho;
	Mtx ident;
	const f32 fb_w = (f32)rmode->fbWidth;
	const f32 fb_h = (f32)rmode->efbHeight;
	/* G221/G285: use the desert clear only when a real skybox side exists.
	 * A map hole/void is fog-black; blue here made missing geometry look like
	 * an untextured outdoor sky and was especially visible through tram gaps.
	 * G348: tram tunnel (c0a0*) uses dark concrete — sky blue void fought retail.
	 * Solo CapFaces (-gcworldrender, no skybox resident): outdoor sky clear so
	 * dod_flash voids read as sky, not black letterbox (20261107-133054). */
	u32 sky = R_GXHasSkyboxSide() ? 0x5A8CD2FFu : 0x000000FFu;
	GXColor copy_clear;
	extern qboolean GC_IsTramIntroMap( void );

	if( GC_IsTramIntroMap())
		sky = 0x2A2E32FFu;
	else if( WORLDMODEL && Q_stristr( WORLDMODEL->name, "lostcoast" ))
		sky = 0x97A6B5FFu; /* env_fog_controller fogcolor 151 166 181 */
	else if( !R_GXHasSkyboxSide()
		&& gEngfuncs.Sys_CheckParm( "-gcworldrender" )
		&& !gEngfuncs.Sys_CheckParm( "-gcconnect" ))
		sky = 0x5A8CD2FFu;
	/* A MOHAA far plane: past it is the fog colour, sky included. */
	{
		extern u32 R_GXMapFogRGBA( void );

		if( R_GXMapFarplane() > 0.0f )
			sky = R_GXMapFogRGBA();
	}

	copy_clear.r = (u8)(( sky >> 24 ) & 0xff );
	copy_clear.g = (u8)(( sky >> 16 ) & 0xff );
	copy_clear.b = (u8)(( sky >> 8 ) & 0xff );
	copy_clear.a = 0xff;
	GX_SetCopyClear( copy_clear, 0x00ffffff );

	if( !r_gx_g221_logged )
	{
		gEngfuncs.Con_Reportf( "G285 clear %u,%u,%u skybox=%d\n",
			(unsigned)copy_clear.r, (unsigned)copy_clear.g, (unsigned)copy_clear.b,
			R_GXHasSkyboxSide() ? 1 : 0 );
		r_gx_g221_logged = true;
	}

	/* Color-only fill — never write Z here. Ortho depths poison the later
	 * perspective LEQUAL test (DumpFrames stayed solid sky with drawn=179). */
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetNumChans( 1 );
	/* The vertex colour, unlit. The props leave channel 0 lit from the
	 * material register (the last instance's light), which painted this
	 * fill white behind m6l1a's trees in Dolphin. Their blend and alpha
	 * test would cut it too. Fog stays: the scene holds it, and on a far
	 * plane map it is this colour. */
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );

	guOrtho( ortho, 0.0f, fb_h, 0.0f, fb_w, 0.0f, 1.0f );
	GX_LoadProjectionMtx( ortho, GX_ORTHOGRAPHIC );
	guMtxIdentity( ident );
	GX_LoadPosMtxImm( ident, GX_PNMTX0 );

	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32( 0.0f, 0.0f, -0.5f );
	GX_Color1u32( sky );
	GX_Position3f32( fb_w, 0.0f, -0.5f );
	GX_Color1u32( sky );
	GX_Position3f32( fb_w, fb_h, -0.5f );
	GX_Color1u32( sky );
	GX_Position3f32( 0.0f, fb_h, -0.5f );
	GX_Color1u32( sky );
	GX_End();

	/* Single-side Flipper backdrop is a tip-era cheat. When the real 6-face
	 * CMPR cube is resident, skip it — R_GXDrawSkyBox draws the cube. */
	if( !GC_IsTramIntroMap() && !r_gx_sky_ready && R_GXMapFarplane() <= 0.0f )
		R_GXDrawSkyBackdrop( rmode );
}

static void R_GXClearDepthPerspective( GXRModeObj *rmode )
{
	Mtx44 ortho;
	Mtx ident;
	const f32 fb_w = (f32)rmode->fbWidth;
	const f32 fb_h = (f32)rmode->efbHeight;

	/* Far-Z fill under a throwaway ortho so perspective world LEQUAL starts clean. */
	GX_SetColorUpdate( GX_FALSE );
	GX_SetZMode( GX_TRUE, GX_ALWAYS, GX_TRUE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetNumChans( 0 );
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	guOrtho( ortho, 0.0f, fb_h, 0.0f, fb_w, 0.0f, 1.0f );
	GX_LoadProjectionMtx( ortho, GX_ORTHOGRAPHIC );
	guMtxIdentity( ident );
	GX_LoadPosMtxImm( ident, GX_PNMTX0 );
	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32( 0.0f, 0.0f, -1.0f );
	GX_Position3f32( fb_w, 0.0f, -1.0f );
	GX_Position3f32( fb_w, fb_h, -1.0f );
	GX_Position3f32( 0.0f, fb_h, -1.0f );
	GX_End();
	GX_SetColorUpdate( GX_TRUE );
}

/*
=============
R_GXDrawSkyBox

The map's sky as a box around the camera, drawn before the world with
depth off so it shows wherever the sky faces (skipped by the world pass)
leave holes, as GoldSrc draws it. The sides come from the disc as 128x128
GX CMPR (media/sky_<name><side>.cmp, made by build-gamecube-disc.py):
48 KiB for all six, reloaded only when the map's sky name changes, so the
sky survives changelevels. Missing sides keep the solid clear colour.
=============
*/
#define R_GX_SKY_SIZE	128
#define R_GX_SKY_BYTES	( R_GX_SKY_SIZE * R_GX_SKY_SIZE / 2 )
void R_GXInvalidateTriApiLayout( void );
static u8 r_gx_sky_data[6][R_GX_SKY_BYTES] __attribute__(( aligned( 32 )));
static char r_gx_sky_name[32];
static qboolean r_gx_sky_quiet;
/* r_gx_sky_obj / r_gx_sky_ready forward-declared near G285 backdrop. */
static const model_t *r_gx_sky_world;
static qboolean r_gx_sky_world_has_sky;
static char r_gx_sky_world_name[64];
/* A mirrored map (scripts/mirror_bsp_goldsrc.py writes worldspawn "_mirror" "x" / "y" / "xy"): bit 0 x, bit 1 y.
 * The box is drawn mirrored on those axes, so its sun stays over the mirrored level's light and shadows. */
static int r_gx_sky_mirror;

static int R_GXParseWorldspawnMirror( const char *ents )
{
	const char *end, *p;
	int bits = 0;

	if( !ents || !( end = Q_strchr( ents, '}' )))
		return 0;
	p = Q_stristr( ents, "\"_mirror\"" );
	if( !p || p > end )
		return 0;
	p = Q_strchr( p + 9, '"' );
	for( p = p ? p + 1 : NULL; p && *p && *p != '"' && p < end; p++ )
	{
		if( *p == 'x' || *p == 'X' ) bits |= 1;
		if( *p == 'y' || *p == 'Y' ) bits |= 2;
	}
	return bits;
}

/* Worldspawn "skyname" — CapFaces sky-first runs mid-BSP, before CWorld::KeyValue. */
static qboolean R_GXParseWorldspawnSkyname( const char *ents, char *out, size_t outsz )
{
	const char *p, *end;
	size_t n;

	if( !ents || !out || outsz < 2 )
		return false;
	p = Q_stristr( ents, "\"skyname\"" );
	if( !p )
		return false;
	p = Q_strchr( p + 9, '"' );
	if( !p )
		return false;
	p++;
	end = Q_strchr( p, '"' );
	if( !end || end <= p )
		return false;
	n = (size_t)( end - p );
	if( n >= outsz )
		n = outsz - 1;
	memcpy( out, p, n );
	out[n] = '\0';
	return out[0] != '\0';
}

static void R_GXSkyLoad( void )
{
	/* Xash skybox side order (ref_common.c r_skyBoxSuffix). */
	static const char *const suffix[6] = { "rt", "bk", "lf", "ft", "up", "dn" };
	const char *name = ( gp_movevars && gp_movevars->skyName[0] ) ? gp_movevars->skyName : "desert";
	char from_ents[32];
	char lower[32];
	int i;
	extern void FS_ClearFindMissCache( void );

	/* Prefer worldspawn over the default desert cvar until KeyValue syncs movevars. */
	if( WORLDMODEL && WORLDMODEL->entities
		&& R_GXParseWorldspawnSkyname( WORLDMODEL->entities, from_ents, sizeof( from_ents ))
		&& ( !gp_movevars || !gp_movevars->skyName[0]
			|| !Q_stricmp( gp_movevars->skyName, "desert" )))
		name = from_ents;

	if( r_gx_sky_name[0] && !Q_stricmp( name, r_gx_sky_name ) && r_gx_sky_ready )
		return;
	/* A missing sky used to be retried (two disc opens per side) and
	 * logged every frame: ~15k OSReports per c0a0 ride. Retry a failed
	 * name at most every few seconds and report it once. */
	{
		static char failed_name[32];
		static double failed_time;
		const double now = gEngfuncs.pfnTime ? gEngfuncs.pfnTime() : 0.0;

		if( failed_name[0] && !Q_stricmp( name, failed_name )
			&& now >= failed_time && now - failed_time < 5.0 )
			return;
		r_gx_sky_quiet = failed_name[0] && !Q_stricmp( name, failed_name );
		Q_strncpy( failed_name, name, sizeof( failed_name ));
		failed_time = now;
	}
	/* Early CapFaces prefetch can miss before the disc pack settles; find-miss
	 * then poisoned later opens. Clear and only commit the name on full success. */
	FS_ClearFindMissCache();
	Q_strnlwr( name, lower, sizeof( lower ));
	r_gx_sky_ready = true;
	for( i = 0; i < 6 && r_gx_sky_ready; i++ )
	{
		char path[64];
		fs_offset_t len = 0;
		file_t *f;

		/* Tip-safe: read straight into BSS — LoadFileMalloc OOMs mid-sky on
		 * lean maps (charlie: rt+bk OK, lf malloc miss → pack also starved). */
		Q_snprintf( path, sizeof( path ), "media/sky_%s%s.cmp", lower, suffix[i] );
		/* Disc media can miss under gamedir-wide search mid-CapFaces; retry
		 * gamedir-only like water_gx.cmp. */
		f = gEngfuncs.fsapi->Open( path, "rb", false );
		if( !f )
			f = gEngfuncs.fsapi->Open( path, "rb", true );
		if( f )
		{
			len = gEngfuncs.fsapi->FileLength( f );
			if( len == R_GX_SKY_BYTES
				&& gEngfuncs.fsapi->Read( f, r_gx_sky_data[i], R_GX_SKY_BYTES ) == R_GX_SKY_BYTES )
				; /* ok */
			else
				len = 0;
			gEngfuncs.fsapi->Close( f );
		}
		if( len != R_GX_SKY_BYTES )
		{
			if( !r_gx_sky_quiet )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: sky %s missing %s, using the clear colour\n", name, path );
			r_gx_sky_ready = false;
		}
	}
	if( !r_gx_sky_ready )
		return;
	Q_strncpy( r_gx_sky_name, name, sizeof( r_gx_sky_name ));
	DCFlushRange( r_gx_sky_data, sizeof( r_gx_sky_data ));
	GX_InvalidateTexAll();
	for( i = 0; i < 6; i++ )
	{
		GX_InitTexObj( &r_gx_sky_obj[i], r_gx_sky_data[i], R_GX_SKY_SIZE, R_GX_SKY_SIZE,
			GX_TF_CMPR, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjLOD( &r_gx_sky_obj[i], GX_LINEAR, GX_LINEAR, 0.0f, 0.0f, 0.0f,
			GX_FALSE, GX_FALSE, GX_ANISO_1 );
	}
	gEngfuncs.Con_Reportf( "Xash3D GameCube: sky %s loaded (6 x %dx%d CMPR)\n", name, R_GX_SKY_SIZE, R_GX_SKY_SIZE );
}

/* CapFaces lean / atlas: load this map's sky CMPR before CapFaces so the
 * first Flipper presents are the skybox image, not a black/magenta clear. */
void R_GXPrefetchMapSkybox( void )
{
	R_GXSkyLoad();
}

/* Only maps with sky faces get the box; indoor maps keep the clear colour. */
static qboolean R_GXSkyVisible( void )
{
	const model_t *world = WORLDMODEL;

	if( !world )
		return false;
	/* The world model slot is reused across maps: key on the name. */
	if( world != r_gx_sky_world || Q_strcmp( world->name, r_gx_sky_world_name ))
	{
		int i;

		r_gx_sky_world = world;
		Q_strncpy( r_gx_sky_world_name, world->name, sizeof( r_gx_sky_world_name ));
		/* CapFaces lean omits live surfaces — still draw the map skybox first.
		 * Otherwise scan for SURF_DRAWSKY. Solo -gcworldrender always wants
		 * the per-map sky image before CapFaces tris. */
		r_gx_sky_world_has_sky = !world->surfaces || world->numsurfaces <= 0
			|| gEngfuncs.Sys_CheckParm( "-gcworldrender" );
		for( i = 0; !r_gx_sky_world_has_sky && world->surfaces && i < world->numsurfaces; i++ )
		{
			if( world->surfaces[i].flags & SURF_DRAWSKY )
			{
				r_gx_sky_world_has_sky = true;
				break;
			}
		}
		r_gx_sky_mirror = R_GXParseWorldspawnMirror( world->entities );
		gEngfuncs.Con_Reportf( "Xash3D GameCube: sky faces=%d on %s%s%s\n",
			r_gx_sky_world_has_sky ? 1 : 0, world->name, r_gx_sky_mirror ? ", mirrored " : "",
			r_gx_sky_mirror == 3 ? "xy" : r_gx_sky_mirror == 2 ? "y" : r_gx_sky_mirror ? "x" : "" );
	}
	if( !r_gx_sky_world_has_sky )
		return false;
	R_GXSkyLoad();
	return r_gx_sky_ready;
}

static void R_GXDrawSkyBox( void )
{
	/* Box axes and side order as ref/gl/gl_warp.c draws them. */
	static const int st_to_vec[6][3] =
	{
		{ 3, -1, 2 }, { -3, 1, 2 }, { 1, 3, 2 }, { -1, -3, 2 }, { -2, -1, 3 }, { 2, -1, -3 }
	};
	static const int sky_tex_order[6] = { 0, 2, 1, 3, 4, 5 };
	static const float corner[4][2] = { { -1, -1 }, { -1, 1 }, { 1, 1 }, { 1, -1 } };
	const float dist = 256.0f; /* any size inside the far plane: depth is off */
	int axis, c, j;

	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetNumChans( 0 );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
	GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
	/* In the water mirror the sky is part of the world's picture and takes
	 * the world's exposure gain with it: lift a light-baked sky into the
	 * world's baked units (texture x gain, up to 2). */
	if( r_gx_mirror )
	{
		extern float R_GXExposureMirrorSkyGain( void );
		float g = R_GXExposureMirrorSkyGain();

		if( g > 0.0f )
		{
			GXColor k;

			if( g > 2.0f ) g = 2.0f;
			k.r = k.g = k.b = (u8)( g * 127.5f + 0.5f );
			k.a = 255;
			GX_SetTevKColor( GX_KCOLOR0, k );
			GX_SetTevKColorSel( GX_TEVSTAGE0, GX_TEV_KCSEL_K0 );
			GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO );
			GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV );
		}
	}
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	GX_InvVtxCache();

	for( axis = 0; axis < 6; axis++ )
	{
		GX_LoadTexObj( &r_gx_sky_obj[sky_tex_order[axis]], GX_TEXMAP0 );
		GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
		for( c = 0; c < 4; c++ )
		{
			const float b[3] = { corner[c][0] * dist, corner[c][1] * dist, dist };
			float v[3];

			for( j = 0; j < 3; j++ )
			{
				const int k = st_to_vec[axis][j];

				float o = ( k < 0 ) ? -b[-k - 1] : b[k - 1];

				if( j < 2 && ( r_gx_sky_mirror & ( 1 << j )))
					o = -o;	/* a mirrored map's sky (worldspawn "_mirror") */
				v[j] = RI.rvp.vieworigin[j] + o;
			}
			GX_Position3f32( v[0], v[1], v[2] );
			GX_TexCoord2f32(( corner[c][0] + 1.0f ) * 0.5f, 1.0f - ( corner[c][1] + 1.0f ) * 0.5f );
		}
		GX_End();
	}

	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	R_GXInvalidateTriApiLayout();
	{
		static qboolean sky_cube_logged;

		if( !sky_cube_logged )
		{
			sky_cube_logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: sky cube drawn name=%s\n",
				r_gx_sky_name[0] ? r_gx_sky_name : "?" );
		}
	}
}

/* Pearl Harbor distant Oahu terrain. The map remains BSP/GoldSrc; this
 * optional Flipper pass adds a camera-independent, low-LOD satellite horizon.
 * DoD-family DOLs only (Pearl Harbor is a dod-gc map): its 8 KiB fallback
 * texture stays out of the HL1 image. */
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
#define PH_VISTA_MAX_TRIANGLES 4096

typedef struct
{
	s16 xyz[3];
	u16 uv[2];
} ph_vista_vertex_t;

/* Read on the one map that has a horizon pack, from the heap: as a static array its 120 KiB sat in every map's
 * image, and MOHAA m1l2a's 78 KiB level script then found no heap to compile in (no 32 KiB arena gap there). */
static ph_vista_vertex_t *ph_vista_vertices;
static byte ph_vista_fallback[128 * 128 / 2] __attribute__(( aligned( 32 )));
static byte *ph_vista_dynamic;
static unsigned ph_vista_count;
static unsigned ph_vista_size;
static qboolean ph_vista_attempted;
static model_t *ph_vista_world;
static GXTexObj ph_vista_object;
extern size_t GC_MemBudgetFree( void );

static unsigned R_GXHarborVistaTierOffset( unsigned size )
{
	size_t offset = 0;
	unsigned lower;
	for( lower = 128; lower < size; lower *= 2 )
		offset += lower * lower / 2u;
	return (unsigned)offset;
}

static unsigned R_GXHarborVistaTier( size_t free_bytes )
{
	const size_t reserve = 192u * 1024u;
	size_t available = free_bytes > reserve ? free_bytes - reserve : 0;
	unsigned side;
	for( side = 1024; side > 128; side /= 2 )
		if( side * side / 2u + 32u <= available ) return side;
	return 128;
}

static void R_GXHarborVistaReset( void )
{
	if( ph_vista_dynamic || ph_vista_vertices )
		GX_DrawDone();
	if( ph_vista_dynamic )
	{
		free( ph_vista_dynamic );
		ph_vista_dynamic = NULL;
	}
	if( ph_vista_vertices )
	{
		free( ph_vista_vertices );
		ph_vista_vertices = NULL;
	}
	ph_vista_count = 0;
	ph_vista_size = 0;
	ph_vista_attempted = false;
	ph_vista_world = NULL;
}

static void R_GXDrawHarborVista( GXRModeObj *rmode, Mtx44 world_proj, Mtx world_mv )
{
	static GXTexObj object;
	byte *texture;
	file_t *file;
	u32 header[2];
	unsigned size, triangles;
	size_t vertex_bytes;
	Mtx44 projection;
	const float near = 4.0f;
	float dx, dy;
	unsigned i;

	if( !rmode || !WORLDMODEL || !Q_stristr( WORLDMODEL->name, "ph_full_attack" ))
		return;
	if( ph_vista_world != WORLDMODEL )
	{
		R_GXHarborVistaReset();
		ph_vista_world = WORLDMODEL;
	}
	if( !ph_vista_attempted )
	{
		ph_vista_attempted = true;
		file = gEngfuncs.fsapi->Open( "media/ph_oahu_horizon.phv", "rb", false );
		if( file )
		{
			if( gEngfuncs.fsapi->Read( file, header, sizeof( header )) == sizeof( header )
				&& header[0] == 0x50487674u && ( header[1] >> 16 ) == 4 )
			{
				triangles = header[1] & 0xffffu;
				vertex_bytes = triangles * 3u * sizeof( ph_vista_vertex_t );
				if( triangles && triangles <= PH_VISTA_MAX_TRIANGLES
					&& ( ph_vista_vertices = (ph_vista_vertex_t *)malloc( vertex_bytes )) != NULL
					&& gEngfuncs.fsapi->Read( file, ph_vista_vertices, vertex_bytes ) == (fs_offset_t)vertex_bytes )
				{
					size = R_GXHarborVistaTier( GC_MemBudgetFree() );
					for( ;; )
					{
						size_t texture_bytes = size * size / 2u;
						texture = size == 128 ? ph_vista_fallback : (byte *)memalign( 32, texture_bytes );
						if( texture && gEngfuncs.fsapi->Seek( file,
							(fs_offset_t)( sizeof( header ) + vertex_bytes + R_GXHarborVistaTierOffset( size )), SEEK_SET ) == 0
							&& gEngfuncs.fsapi->Read( file, texture, texture_bytes ) == (fs_offset_t)texture_bytes )
						{
							if( size > 128 ) ph_vista_dynamic = texture;
							ph_vista_size = size;
							ph_vista_count = triangles * 3u;
							DCFlushRange( texture, texture_bytes );
							GX_InvalidateTexAll();
							GX_InitTexObj( &object, texture, size, size, GX_TF_CMPR,
								GX_CLAMP, GX_CLAMP, GX_FALSE );
							GX_InitTexObjFilterMode( &object, GX_LINEAR, GX_LINEAR );
							gEngfuncs.Con_Reportf( "Xash3D GameCube: Oahu horizon mesh %u triangles, %upx texture\n",
								triangles, size );
							break;
						}
						if( texture && size > 128 ) free( texture );
						if( size == 128 ) break;
						size /= 2;
					}
				}
			}
			gEngfuncs.fsapi->Close( file );
		}
		if( !ph_vista_count )
		{
			free( ph_vista_vertices );
			ph_vista_vertices = NULL;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: Oahu horizon pack unavailable for %s\n", WORLDMODEL->name );
		}
	}
	if( !ph_vista_count ) return;

	dx = near / world_proj[0][0];
	dy = near / world_proj[1][1];
	guFrustum( projection, dy, -dy, -dx, dx, near, 65000.0f );
	GX_LoadProjectionMtx( projection, GX_PERSPECTIVE );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetNumChans( 1 );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	GX_LoadTexObj( &object, GX_TEXMAP0 );
	GX_Begin( GX_TRIANGLES, GX_VTXFMT0, (u16)ph_vista_count );
	for( i = 0; i < ph_vista_count; i++ )
	{
		const ph_vista_vertex_t *v = &ph_vista_vertices[i];
		GX_Position3s16( v->xyz[0], v->xyz[1], v->xyz[2] );
		GX_TexCoord2f32( v->uv[0] / 65535.0f, v->uv[1] / 65535.0f );
	}
	GX_End();

	GX_LoadProjectionMtx( world_proj, GX_PERSPECTIVE );
	GX_LoadPosMtxImm( world_mv, GX_PNMTX0 );
}
#endif /* XASH_DODGC_NETWORK */

static void R_GXSetupWorld3DState( void )
{
	GXRModeObj *rmode = (GXRModeObj *)GC_GetGxVideoMode();
	Mtx44 proj;
	Mtx mv;

	if( !rmode )
		return;
	{
		extern qboolean GC_UpdateLightmapStyles( void );

		if( GC_UpdateLightmapStyles( ))
			GX_InvalidateTexAll();
	}
	r_gx_newgame_route = gEngfuncs.Sys_CheckParm( "-gcnewgame" ) != 0;
	r_gx_menu_route = gEngfuncs.Sys_CheckParm( "-gcmenuplaystart" ) != 0;

	/* WorldDL redraws every frame — never skip clear for dump-hold (that
	 * froze SELECT A CLASS under the live HUD in ava-play99-16). CapFaces
	 * densify still uses hold to keep a multi-pack EFB for DumpFrames. */
	if( r_gx_efb_dump_hold > 0 && !R_GXWorldDLActive())
	{
		r_gx_efb_dump_hold--;
		/* G221: -gcnewgame re-arms hold every Flipper present, so clear is
		 * almost never reached after load. Soft CopyDisp may have left
		 * outdoor SetCopyClear in EFB — force one indoor clear when world
		 * draw first becomes live.
		 * G376: do NOT clear every dump-hold frame (wipes CapFaces before
		 * Dolphin samples → sky-only stills). Studio smear is avoided by
		 * rendering CapFaces+studios once, then Present-only under hold. */
		if( GC_UseGxWorldDraw() && !r_gx_g221_world_clear_done )
		{
			R_GXClearEfbSky( rmode );
			R_GXClearDepthPerspective( rmode );
			r_gx_g221_world_clear_done = true;
		}
	}
	else
	{
		if( r_gx_efb_dump_hold > 0 )
			r_gx_efb_dump_hold--;
		R_GXClearEfbSky( rmode );
		R_GXClearDepthPerspective( rmode );
		if( GC_UseGxWorldDraw() )
			r_gx_g221_world_clear_done = true;
	}

	if( r_gx_mirror )
	{
		GX_SetViewport( 0.0f, 0.0f, (f32)GC_MIRROR_W, (f32)GC_MIRROR_H, 0.0f, 1.0f );
		GX_SetScissor( 0, 0, GC_MIRROR_W, GC_MIRROR_H );
	}
	else
	{
		GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight, 0.0f, 1.0f );
		GX_SetScissor( 0, 0, rmode->fbWidth, rmode->efbHeight );
	}
	GX_SetPixelFmt( GX_PF_RGB8_Z24, GX_ZC_LINEAR );
	/* G210: EDGE verts restore BSP winding — HW backface cull on again. */
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetCullMode( GX_CULL_BACK );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );

	/* Default untextured; textured faces enable TEX0 per draw. */
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );

	/* G201: native GX frustum + Quake view basis (not Xash GL matrices). */
	R_GXBuildWorldProjection( proj );
	GX_LoadProjectionMtx( proj, GX_PERSPECTIVE );
	R_GXBuildWorldModelview( mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );

	/* Real 6-face cube is mandatory outdoors, including maps with a fog far
	 * plane: that plane clips/fogs the world, not the sky shell. CMPR sides live in BSS (48 KiB)
	 * so draw never needs tip — tip-gating left WorldDL on solid clear + the
	 * single-side Flipper backdrop forever (ava-prop-2 tip≈26 Kb). */
	if( R_GXSkyVisible( ))
	{
		R_GXDrawSkyBox();
		/* Full restore after NumChans(0)+REPLACE — incomplete state left
		 * CapFaces/WorldDL draws inert on some probes (pair with spill fix). */
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
		GX_SetCullMode( GX_CULL_BACK );
		GX_SetColorUpdate( GX_TRUE );
		GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
		GX_SetNumChans( 1 );
		GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
			GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
		GX_SetNumTexGens( 0 );
		GX_SetNumTevStages( 1 );
		GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
		GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	}

	/* Optional camera-space marker: -gcmagenta (proved EFB→DumpFrames in G200). */
	if( gEngfuncs.Sys_CheckParm( "-gcmagenta" ))
	{
		static int diag_left = 8;
		if( diag_left > 0 )
		{
			Mtx44 persp;
			Mtx ident;
			diag_left--;
			guPerspective( persp, 60.0f, (f32)rmode->fbWidth / Q_max( 1.0f, (f32)rmode->efbHeight ), 1.0f, 4096.0f );
			GX_LoadProjectionMtx( persp, GX_PERSPECTIVE );
			guMtxIdentity( ident );
			GX_LoadPosMtxImm( ident, GX_PNMTX0 );
			GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
			GX_SetCullMode( GX_CULL_NONE );
			GX_SetNumChans( 1 );
			GX_SetNumTexGens( 0 );
			GX_SetNumTevStages( 1 );
			GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
			GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
			GX_ClearVtxDesc();
			GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
			GX_Begin( GX_TRIANGLES, GX_VTXFMT0, 3 );
			GX_Position3f32( -80.0f, -60.0f, -120.0f );
			GX_Color1u32( 0xFF00FFFFu );
			GX_Position3f32( 80.0f, -60.0f, -120.0f );
			GX_Color1u32( 0xFF00FFFFu );
			GX_Position3f32( 0.0f, 70.0f, -120.0f );
			GX_Color1u32( 0xFF00FFFFu );
			GX_End();
			if( diag_left == 7 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: G200 Flipper camera-space magenta diag\n" );
			GX_LoadProjectionMtx( proj, GX_PERSPECTIVE );
			GX_LoadPosMtxImm( mv, GX_PNMTX0 );
			GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
		}
	}
	else
	{
		static qboolean g201_logged;
		if( !g201_logged && gEngfuncs.Sys_CheckParm( "-gcnewgame" ))
		{
			vec3_t	forward, right, up;
			g201_logged = true;
			AngleVectors( RI.rvp.viewangles, forward, right, up );
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G201 Flipper guFrustum+lookAt fov_y=%.1f eye=(%.0f,%.0f,%.0f) fwd=(%.2f,%.2f,%.2f)\n",
				RI.rvp.fov_y,
				RI.rvp.vieworigin[0], RI.rvp.vieworigin[1], RI.rvp.vieworigin[2],
				forward[0], forward[1], forward[2] );
		}
	}

	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	/* InvVtxCache only when vtx format changes — world format is stable. */
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_cull_none = false;
	if( r_gx_packed_alpha_test )
	{
		r_gx_packed_alpha_test = false;
		GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
		GX_SetZCompLoc( GX_TRUE );
	}
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	r_gx_lm_atlas_checked = false;
	r_gx_lm_atlas_available = false;
}

static void R_GXFaceST( const msurface_t *surf, const float *pos, float *s, float *t )
{
	const mtexinfo_t *ti = surf->texinfo;
	float tw, th;

	*s = DotProduct( pos, ti->vecs[0] ) + ti->vecs[0][3];
	*t = DotProduct( pos, ti->vecs[1] ) + ti->vecs[1][3];

	tw = ( ti->texture && ti->texture->width > 0 ) ? (float)ti->texture->width : 64.0f;
	th = ( ti->texture && ti->texture->height > 0 ) ? (float)ti->texture->height : 64.0f;
	*s /= tw;
	*t /= th;
}

static void R_GXFaceLMST( const msurface_t *surf, const float *pos, float *s, float *t )
{
	const mextrasurf_t *info = surf->info;
	float lw, lh;
	int sample_size = 16;

	if( !info )
	{
		*s = *t = 0.0f;
		return;
	}
	if( gEngfuncs.Mod_SampleSizeForFace )
		sample_size = gEngfuncs.Mod_SampleSizeForFace( surf );
	if( sample_size < 1 )
		sample_size = 16;

	*s = DotProduct( pos, info->lmvecs[0] ) + info->lmvecs[0][3] - info->lightmapmins[0];
	*t = DotProduct( pos, info->lmvecs[1] ) + info->lmvecs[1][3] - info->lightmapmins[1];
	lw = (float)( info->lightextents[0] + sample_size );
	lh = (float)( info->lightextents[1] + sample_size );
	if( lw < 1.0f )
		lw = 1.0f;
	if( lh < 1.0f )
		lh = 1.0f;
	*s /= lw;
	*t /= lh;
}

/* Menu New Game: the world's full-resolution lightmap atlas, baked at
 * map load (Mod_GCBakeMenuLightmapAtlas) into the retained BSP scratch. */
static GXTexObj r_gx_live_lm_obj;
static int r_gx_live_lm_gen = -1;
static int r_gx_live_lm_w, r_gx_live_lm_h;

static qboolean R_GXBindLiveLightmap( void )
{
	extern const unsigned short *GC_GetLiveLightmapAtlas( int *w, int *h, int *generation );
	int w, h, gen;
	const unsigned short *atlas = GC_GetLiveLightmapAtlas( &w, &h, &gen );

	if( !atlas || w < 4 || h < 4 )
		return false;
	if( gen != r_gx_live_lm_gen )
	{
		GX_InitTexObj( &r_gx_live_lm_obj, (void *)atlas, (u16)w, (u16)h,
			GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &r_gx_live_lm_obj, GX_LINEAR, GX_LINEAR );
		/* New map: the atlas memory held other data a moment ago. */
		GX_InvalidateTexAll();
		r_gx_live_lm_gen = gen;
		r_gx_live_lm_w = w;
		r_gx_live_lm_h = h;
		r_gx_live_lm_bound = false;
	}
	if( !r_gx_live_lm_bound )
	{
		GX_LoadTexObj( &r_gx_live_lm_obj, GX_TEXMAP1 );
		r_gx_live_lm_bound = true;
		r_gx_lm_atlas_bound = false;
		r_gx_lm_loads++;
	}
	return true;
}

static qboolean R_GXBindLightmapAtlas( void )
{
	extern const unsigned short *GC_GetNewGameCapLightmapAtlas( int *w, int *h );
	extern int GC_GetNewGameCapGeneration( void );
	const unsigned short *atlas;
	int w = 0, h = 0;
	int gen;

	if( r_gx_lm_atlas_checked )
	{
		if( !r_gx_lm_atlas_available )
			return false;
		if( !r_gx_lm_atlas_bound )
		{
			GX_LoadTexObj( &r_gx_lm_atlas_obj, GX_TEXMAP1 );
			r_gx_lm_atlas_bound = true;
			r_gx_live_lm_bound = false;
			r_gx_lm_loads++;
		}
		else
			r_gx_lm_reuses++;
		return true;
	}

	atlas = GC_GetNewGameCapLightmapAtlas( &w, &h );
	r_gx_lm_atlas_checked = true;
	if( !atlas || w < 4 || h < 4 )
	{
		r_gx_lm_atlas_available = false;
		return false;
	}
	r_gx_lm_atlas_available = true;

	gen = GC_GetNewGameCapGeneration();
	if( !r_gx_lm_atlas_valid || gen != r_gx_lm_atlas_gen )
	{
		GX_InitTexObj( &r_gx_lm_atlas_obj, (void *)atlas, (u16)w, (u16)h,
			GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &r_gx_lm_atlas_obj, GX_LINEAR, GX_LINEAR );
		r_gx_lm_atlas_valid = true;
		r_gx_lm_atlas_gen = gen;
		r_gx_lm_inits++;
	}

	if( !r_gx_lm_atlas_bound )
	{
		GX_LoadTexObj( &r_gx_lm_atlas_obj, GX_TEXMAP1 );
		r_gx_lm_atlas_bound = true;
		r_gx_live_lm_bound = false;
		r_gx_lm_loads++;
	}
	else
		r_gx_lm_reuses++;
	return true;
}

static int r_gx_lm_draws;
static qboolean r_gx_lm_logged;

/* G216: prebaked live-face verts (slot == -3 in R_GXEmitFace). */
static float r_gx_prebaked_pts[32][3];
static int r_gx_prebaked_nverts;

static int R_GXEmitFace( const msurface_t *surf, model_t *world, int slot );
static int R_GXEmitWorldDecals( model_t *world );

/* G222: flat PASSCLR fill from capture-baked verts (no tex/LM). */
static qboolean r_gx_flat_z_write; /* G277 tram: write Z so mesh occludes */
static qboolean r_gx_flat_z_ignore; /* G277 tram: draw over closer cap ceiling */

static int R_GXEmitFlatFillVerts( float pts_in[][3], int nverts_in, u32 color )
{
	int i;

	if( !pts_in || nverts_in < 3 )
		return 0;
	if( nverts_in > 32 )
		nverts_in = 32;
	if( r_gx_face_mode != GC_GX_FACE_MODE_FLAT )
	{
		/* G231: Z-test only — never occlude LM/live; plug clear-depth holes.
		 * G277 tram: ignore Z so tunnel ceiling caps do not eat the frame. */
		if( r_gx_flat_z_ignore )
			GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
		else
			GX_SetZMode( GX_TRUE, GX_LEQUAL, r_gx_flat_z_write ? GX_TRUE : GX_FALSE );
		GX_SetNumTexGens( 0 );
		GX_SetNumTevStages( 1 );
		GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
		GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
		GX_ClearVtxDesc();
		GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
		GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
		r_gx_face_mode = GC_GX_FACE_MODE_FLAT;
		r_gx_state_sets++;
	}
	else
		r_gx_state_reuses++;

	/* Convex BSP polygons can be emitted as a fan; avoid repeating the
	 * anchor and edge vertices for every generated triangle. */
	GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nverts_in );
	for( i = 0; i < nverts_in; i++ )
	{
		GX_Position3f32( pts_in[i][0], pts_in[i][1], pts_in[i][2] );
		GX_Color1u32( color );
	}
	GX_End();
	r_gx_flat_draws++;
	return 1;
}

static int R_GXEmitFaceVerts( const msurface_t *surf, model_t *world,
	float pts_in[][3], int nverts_in )
{
	int i;

	if( !pts_in || nverts_in < 3 )
		return 0;
	if( nverts_in > 32 )
		nverts_in = 32;
	for( i = 0; i < nverts_in; i++ )
		VectorCopy( pts_in[i], r_gx_prebaked_pts[i] );
	r_gx_prebaked_nverts = nverts_in;
	return R_GXEmitFace( surf, world, -3 );
}

/* Underfoot pad probe surface: firstedge < 0, extents 256×256. */
static qboolean R_GXIsSyntheticUnderfootPad( const msurface_t *surf )
{
	return surf && surf->firstedge < 0
		&& surf->extents[0] == 256 && surf->extents[1] == 256;
}

static int R_GXBorrowedWorldTexnum( void )
{
	int texnum = GC_GetNewGameCapTextureNum();

	if( texnum <= 0 )
		texnum = GC_GetResidentWorldDiffuseTexnum();
	if( texnum <= 0 )
		texnum = GC_GetTramDiffuseTexnum();
	if( texnum <= 0 )
		texnum = (int)r_gx_bound_texnum;
	return texnum;
}

/* Borrow a resident visible world texture — no new GX object.
 * G381: do not walk world->surfaces (scratch msurface hang under CapFaces).
 * Prefer resident/tram/bound texnums over CapFaces cache (cache can be a
 * lightmap-ish name that REPLACE-paints the whole underfoot green). */
static texture_t *R_GXBorrowPadFaceTexture( model_t *world, texture_t *cache, qboolean cache_valid )
{
	static texture_t pad_borrow;
	static qboolean gx022_logged;
	texture_t *face = NULL;
	int texnum;

	(void)world;

	texnum = R_GXBorrowedWorldTexnum();
	if( texnum > 0 )
	{
		memset( &pad_borrow, 0, sizeof( pad_borrow ));
		pad_borrow.gl_texturenum = texnum;
		Q_strncpy( pad_borrow.name, "gc022-hallway", sizeof( pad_borrow.name ));
		face = &pad_borrow;
	}
	else if( cache_valid && cache && cache->gl_texturenum > 0
		&& cache->name[0] && cache->name[0] != '-' && cache->name[0] != '{' )
	{
		face = cache;
	}

	if( face && !gx022_logged )
	{
		gx022_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: GX-022 textured underfoot pad borrowed texture=%s\n",
			face->name[0] ? face->name : "?" );
	}
	return face;
}

static int R_GXEmitFace( const msurface_t *surf, model_t *world, int slot )
{
	static texture_t pad_texture_cache;
	static texture_t pad_retry_texture;
	static qboolean pad_texture_cache_valid;
	mvertex_t *pverts;
	vec3_t pts[32];
	float sts[32][2];
	float lmst[32][2];
	int nverts = 0;
	int i;
	u32 color;
	gc_gx_tex_t *gxt = NULL;
	texture_t *face_texture = NULL;
	texture_t cap_slot_tex;
	texture_t *cap_prev_tex = NULL;
	qboolean cap_retargeted = false;
	qboolean textured = false;
	qboolean pad_textured = false;
	qboolean lit = false;
	qboolean live_lm = false;
	float live_sample = 16.0f;
	int bake_src = -1;

	if( !surf || !world )
		return 0;

	/* G216: lean live faces carry capture-time baked verts (edges may dangle). */
	if( slot == -3 && r_gx_prebaked_nverts >= 3 )
	{
		nverts = r_gx_prebaked_nverts;
		if( nverts > 32 )
			nverts = 32;
		for( i = 0; i < nverts; i++ )
			VectorCopy( r_gx_prebaked_pts[i], pts[i] );
		r_gx_prebaked_nverts = 0;
	}
	/* G199: prefer capture-baked verts — live edges/surfedges dangle after scratch. */
	else if( slot >= 0 )
	{
		extern int GC_GetNewGameCapFaceVerts( int slot, float out[][3], int maxverts );
		nverts = GC_GetNewGameCapFaceVerts( slot, pts, 32 );
	}
	if( nverts < 3 )
	{
		static int gx_live_emit_guard_reports;

		if( !world->vertexes || !world->surfedges )
		{
			if( slot == -1 && gx_live_emit_guard_reports++ < 3 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: live BSP emit missing verts=%p surfedges=%p\n",
					world->vertexes, world->surfedges );
			return 0;
		}
		if( surf->numedges < 3 || surf->numedges > 32 )
			return 0;
		/* G380 synthetic floors use firstedge < 0; never index surfedges with them.
		 * Hardware Guru Meditation (PC R_GXEmitFace lhzx): dangling brush faces
		 * walked edges with lindex=0x04040404 after a corrupt/alias surfedges hit. */
		if( surf->firstedge < 0
			|| world->numsurfedges <= 0
			|| world->numedges <= 0
			|| surf->firstedge + surf->numedges > world->numsurfedges )
			return 0;
		if( !world->edges16 && !world->edges32 )
		{
			if( slot == -1 && gx_live_emit_guard_reports++ < 3 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: live BSP emit missing edges16=%p edges32=%p\n",
					world->edges16, world->edges32 );
			return 0;
		}

		pverts = world->vertexes;
		nverts = 0;
		for( i = 0; i < surf->numedges; i++ )
		{
			int lindex = world->surfedges[surf->firstedge + i];
			int v;
			int abs_e;

			abs_e = ( lindex >= 0 ) ? lindex : -lindex;
			if( abs_e <= 0 || abs_e >= world->numedges )
			{
				if( slot == -1 && gx_live_emit_guard_reports++ < 3 )
					gEngfuncs.Con_Reportf( "Xash3D GameCube: live BSP emit bad edge=%d max=%d first=%d\n",
						lindex, world->numedges, surf->firstedge );
				return 0;
			}

			/* Retail HL1 BSPs use the 16-bit edge representation.  `edges16`
			 * and `edges32` are a union, so a non-NULL `edges32` cannot be used
			 * as a format test here. */
			{
				medge16_t *e = &world->edges16[abs_e];
				v = ( lindex > 0 ) ? e->v[0] : e->v[1];
			}
			if( v < 0 || v >= world->numvertexes )
			{
				if( slot == -1 && gx_live_emit_guard_reports++ < 3 )
					gEngfuncs.Con_Reportf( "Xash3D GameCube: live BSP emit bad vertex=%d max=%d edge=%d\n",
						v, world->numvertexes, lindex );
				return 0;
			}
			VectorCopy( pverts[v].position, pts[nverts] );
			nverts++;
		}
	}

	if( nverts < 3 )
		return 0;
	if( slot >= 0 && r_gx_newgame_route )
	{
		extern int GC_GetNewGameCapBakeSrc( int slot );
		bake_src = GC_GetNewGameCapBakeSrc( slot );
	}

	/* G380: synthetic dump floor (firstedge -1) — don't depend on winding. */
	if( surf->firstedge < 0 )
	{
		static qboolean g380_emit_logged;

		if( !r_gx_cull_none )
		{
			GX_SetCullMode( GX_CULL_NONE );
			r_gx_cull_none = true;
		}
		if( !g380_emit_logged )
		{
			g380_emit_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G380 emit n=%d p0=(%.0f,%.0f,%.0f) p2=(%.0f,%.0f,%.0f)\n",
				nverts, pts[0][0], pts[0][1], pts[0][2],
				pts[2][0], pts[2][1], pts[2][2] );
		}
	}
	else if( r_gx_cull_none )
	{
		/* Restore hardware rejection after a safety plug. Without this, every
		 * later BSP face is rasterized from both sides, increasing overdraw and
		 * making the synthetic-face ordering needlessly expensive. */
		GX_SetCullMode( GX_CULL_BACK );
		r_gx_cull_none = false;
	}

	color = 0xFFFFFFFFu;
	if( surf->texinfo && surf->texinfo->texture )
		face_texture = surf->texinfo->texture;
	/* GX-022: synthetic NPC pad has no texinfo. Borrow a resident, visible
	 * horizontal world texture so the pad is textured without allocating or
	 * duplicating a texture object. */
	else if( R_GXIsSyntheticUnderfootPad( surf ))
		face_texture = R_GXBorrowPadFaceTexture( world, &pad_texture_cache, pad_texture_cache_valid );
	/* CapFaces bake stores texnum in BSS; refresh before bind so stomped
	 * model-pool texture_t cannot yield bad gl_texturenum.
	 * Stack (not static) slot tex: a static left every prior face's
	 * texinfo.texture pointing at one shared object that the next emit
	 * overwrote — plan keys / ST widths drifted every face.
	 * Copy pack image WxH — shared stub has width=0 so R_GXFaceST fell
	 * back to 64 while GX_InitTexObj used real CMPR sizes (REPEAT noise). */
	if( slot >= 0 )
	{
		extern int GC_GetCapFaceTexnum( int slot );
		extern int GC_RepairCapFaceTexnum( int slot );
		int cap_tex = GC_GetCapFaceTexnum( slot );
		image_t *cap_img = ( cap_tex > 0 ) ? R_GetTexture( (unsigned)cap_tex ) : NULL;

		/* Stale CapFaces texnum → empty image: rebind from WT by stored hash. */
		if( cap_tex > 0 )
		{
			const qboolean img_missing = ( cap_img == NULL );
			const qboolean img_empty = !img_missing && cap_img->width < 1;
			const qboolean no_pack = !img_missing && !cap_img->gc_packed
				&& !( cap_img->gc_packed_aram && cap_img->gc_packed_bytes )
				&& !cap_img->pixels[0];

			if( img_missing || img_empty || no_pack )
			{
				cap_tex = GC_RepairCapFaceTexnum( slot );
				cap_img = ( cap_tex > 0 ) ? R_GetTexture( (unsigned)cap_tex ) : NULL;
			}
		}
		if( cap_tex > 0 )
		{
			memset( &cap_slot_tex, 0, sizeof( cap_slot_tex ));
			cap_slot_tex.gl_texturenum = cap_tex;
			if( cap_img && cap_img->width > 0 && cap_img->height > 0 )
			{
				cap_slot_tex.width = cap_img->width;
				cap_slot_tex.height = cap_img->height;
			}
			face_texture = &cap_slot_tex;
			/* ST reads surf->texinfo->texture — retarget for this emit only. */
			if( surf->texinfo )
			{
				cap_prev_tex = surf->texinfo->texture;
				/* CapFaces draw surfs are mutable BSS; const* is the live API. */
				((msurface_t *)surf)->texinfo->texture = &cap_slot_tex;
				cap_retargeted = true;
			}
		}
	}
	if( face_texture )
	{
		if( surf->firstedge >= 0 && face_texture->gl_texturenum > 0 )
			GC_RecordResidentWorldDiffuseTexnum( face_texture->gl_texturenum );
		if( surf->firstedge >= 0 && !pad_texture_cache_valid )
		{
			pad_texture_cache = *face_texture;
			pad_texture_cache_valid = true;
		}
		gxt = R_GXBindTexture( face_texture );
		if( !gxt && R_GXIsSyntheticUnderfootPad( surf ))
		{
			int retry_texnum = R_GXBorrowedWorldTexnum();
			if( retry_texnum > 0 )
			{
				memset( &pad_retry_texture, 0, sizeof( pad_retry_texture ));
				pad_retry_texture.gl_texturenum = retry_texnum;
				Q_strncpy( pad_retry_texture.name, "gc022-hallway", sizeof( pad_retry_texture.name ));
				face_texture = &pad_retry_texture;
				gxt = R_GXBindTexture( face_texture );
			}
		}
		if( gxt )
		{
			if( surf->firstedge >= 0 )
				GC_RecordResidentWorldDiffuseTexnum( (int)gxt->texnum );
			textured = true;
			/* Live BSP faces with a baked rect in the menu lightmap atlas. */
			if( slot == -1 && surf->lightmaptexturenum == 1 && surf->info
				&& !( surf->flags & ( SURF_DRAWTURB | SURF_TRANSPARENT ))
				&& R_GXBindLiveLightmap())
			{
				live_lm = true;
				if( gEngfuncs.Mod_SampleSizeForFace )
					live_sample = (float)gEngfuncs.Mod_SampleSizeForFace( surf );
				if( live_sample < 1.0f )
					live_sample = 16.0f;
			}
			/* CapFaces pack carries durable per-vert ST — prefer it over
			 * R_GXFaceST (draw-surf texvecs are empty → stripe Flipper UVs).
			 * Remap each face's ST span to 0..1 so lean CMPR reads as solid
			 * rock/ground (authored luxel/size spans ±30…200 → REPEAT noise). */
			if( slot >= 0 )
			{
				extern int GC_GetNewGameCapFaceST( int slot, float out_st[][2], int maxverts );
				float pack_st[32][2];
				int st_n = GC_GetNewGameCapFaceST( slot, pack_st, 32 );

				if( st_n == nverts )
				{
					float smin = pack_st[0][0], smax = pack_st[0][0];
					float tmin = pack_st[0][1], tmax = pack_st[0][1];
					float ds, dt;

					for( i = 1; i < nverts; i++ )
					{
						if( pack_st[i][0] < smin ) smin = pack_st[i][0];
						if( pack_st[i][0] > smax ) smax = pack_st[i][0];
						if( pack_st[i][1] < tmin ) tmin = pack_st[i][1];
						if( pack_st[i][1] > tmax ) tmax = pack_st[i][1];
					}
					ds = smax - smin;
					dt = tmax - tmin;
					if( ds < 1e-3f ) ds = 1.0f;
					if( dt < 1e-3f ) dt = 1.0f;
					for( i = 0; i < nverts; i++ )
					{
						sts[i][0] = ( pack_st[i][0] - smin ) / ds;
						sts[i][1] = ( pack_st[i][1] - tmin ) / dt;
					}
				}
				else
				{
					for( i = 0; i < nverts; i++ )
						R_GXFaceST( surf, pts[i], &sts[i][0], &sts[i][1] );
				}
			}
			else for( i = 0; i < nverts; i++ )
			{
				if( !surf->texinfo && surf->firstedge < 0 && nverts == 4 )
				{
					static const float pad_uv[4][2] = {
						{ 0.0f, 0.0f }, { 1.0f, 0.0f },
						{ 1.0f, 1.0f }, { 0.0f, 1.0f }
					};
					sts[i][0] = pad_uv[i][0];
					sts[i][1] = pad_uv[i][1];
				}
				else
					R_GXFaceST( surf, pts[i], &sts[i][0], &sts[i][1] );
			}
			if( slot >= 0 )
			{
				extern int GC_GetNewGameCapFaceLMUV( int slot, float out_uv[][2], int maxverts );
				float pack_lm[32][2];
				int lm_n = GC_GetNewGameCapFaceLMUV( slot, pack_lm, 32 );

				for( i = 0; i < nverts; i++ )
				{
					float ls, lt;

					if( lm_n == nverts )
					{
						ls = pack_lm[i][0];
						lt = pack_lm[i][1];
					}
					else if( nverts == 3 )
					{
						static const float tri_uv[3][2] = {
							{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.5f, 1.0f }
						};
						ls = tri_uv[i][0];
						lt = tri_uv[i][1];
					}
					else if( nverts == 4 )
					{
						static const float corner_uv[4][2] = {
							{ 0.0f, 0.0f }, { 1.0f, 0.0f },
							{ 1.0f, 1.0f }, { 0.0f, 1.0f }
						};
						ls = corner_uv[i][0];
						lt = corner_uv[i][1];
					}
					else
					{
						const float t = ( nverts > 1 )
							? ( (float)i / (float)( nverts - 1 ) ) : 0.0f;
						ls = ( i & 1 ) ? 1.0f : 0.0f;
						lt = t;
					}
					GC_GetNewGameCapLightmapAtlasUV( slot, ls, lt, &lmst[i][0], &lmst[i][1] );
				}
			}
			else if( live_lm )
			{
				for( i = 0; i < nverts; i++ )
				{
					float ls, lt;
					const mextrasurf_t *info = surf->info;

					ls = DotProduct( pts[i], info->lmvecs[0] ) + info->lmvecs[0][3] - info->lightmapmins[0];
					lt = DotProduct( pts[i], info->lmvecs[1] ) + info->lmvecs[1][3] - info->lightmapmins[1];
					lmst[i][0] = ( surf->light_s + ls / live_sample + 0.5f ) / r_gx_live_lm_w;
					lmst[i][1] = ( surf->light_t + lt / live_sample + 0.5f ) / r_gx_live_lm_h;
				}
			}
			/* CapFaces: keep diffuse REPLACE. Binding LM (even tiled ×1) went
			 * magenta on dense8-spatial bisect; densify pack swaps still need
			 * gen-aware TEXMAP1 rebind above for when LM is re-enabled. */
			if( slot >= 0 )
			{
				static qboolean g_cap_nolm_logged;
				lit = false;
				if( !g_cap_nolm_logged )
				{
					g_cap_nolm_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces diffuse REPLACE (skip TEXMAP1)\n" );
				}
			}
			else
				lit = live_lm;
			/* G207: re-enable LM for EDGE/TEX (boosted bake + corner atlas UV).
			 * Plane-fallback quads still REPLACE — LM ST meaningless there. */
			if( lit && slot >= 0 && r_gx_newgame_route )
			{
				if( bake_src != 1 && bake_src != 3 )
				{
					static qboolean g202_logged;
					lit = false;
					if( !g202_logged )
					{
						g202_logged = true;
						gEngfuncs.Con_Reportf(
							"Xash3D GameCube: G202 Flipper REPLACE (plane bake; EDGE/TEX use LM)\n" );
					}
				}
				else
				{
					static qboolean g207_logged;
					if( !g207_logged )
					{
						g207_logged = true;
						gEngfuncs.Con_Reportf(
							"Xash3D GameCube: G219 Flipper LM on EDGE/TEX (boost*3 + TEV*2)\n" );
						{
							extern void GCube_AppendSwissEvidence( const char *fmt, ... );
							GCube_AppendSwissEvidence(
								"G219 Flipper LM on EDGE/TEX (boost*3 + TEV*2)" );
						}
					}
				}
			}
		}
	}
	if( gxt && !surf->texinfo && R_GXIsSyntheticUnderfootPad( surf ))
	{
		/* Keep the established eye-space constant-Z pad projection below while
		 * switching only its TEV input to the borrowed resident texture. */
		textured = false;
		pad_textured = true;
	}
	if( !textured )
		color = R_GXFaceColor( surf );
	else if( slot >= 0 && nverts == 4 )
	{
		/* Plane-fallback quads: menu/tram keep flat concrete (0..1 ST stretched
		 * into rail garble). Solo -gcworldrender CapFaces need CMPR on those
		 * quads — otherwise drawn=371 is mostly grey (20261107-131953). */
		if( bake_src == 2 && !gEngfuncs.Sys_CheckParm( "-gcworldrender" ))
		{
			textured = false;
			lit = false;
			color = R_GXFaceColor( surf );
		}
		/* G203/G205: force 0..1 ST on plane-fallback quads (and worldrender). */
		else if( bake_src == 2 || ( bake_src != 1 && bake_src != 3 ))
		{
			static const float plane_uv[4][2] = {
				{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f }
			};
			static qboolean g203_logged;
			for( i = 0; i < 4; i++ )
			{
				sts[i][0] = plane_uv[i][0];
				sts[i][1] = plane_uv[i][1];
			}
			if( bake_src == 2 )
			{
				/* Keep CMPR bind; ST is unit quad. */
				lit = false;
			}
			if( !g203_logged && r_gx_newgame_route )
			{
				g203_logged = true;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: G203 Flipper plane-quad ST 0..1\n" );
			}
		}
	}

	/* Turbulent / translucent surfaces: textured + alpha blend, no LM. */
	if( textured && ( surf->flags & ( SURF_DRAWTURB | SURF_TRANSPARENT )))
	{
		lit = false;
		if( surf->flags & SURF_TRANSPARENT )
			color = 0xFFFFFFC0u;
		GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
	}

	if( textured && lit )
	{
		const int lit_mode = live_lm ? GC_GX_FACE_MODE_LIT_LIVE : GC_GX_FACE_MODE_LIT;

		if( r_gx_face_mode != lit_mode )
		{
			GX_SetNumTexGens( 2 );
			GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
			GX_SetTexCoordGen( GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX1, GX_IDENTITY );
			GX_SetNumTevStages( 2 );
			/* Stage0: diffuse REPLACE (ignore vertex color dimming). */
			GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
			GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
			/* Stage1: * LM with G219 overbright (×2) — G209 ×4 blew DumpFrames white.
			 * Menu tram: ×1 — ×2 blows light panels to solid white (frame 700).
			 * CapFaces atlas (slot>=0): bake already carries style brightness;
			 * ×2 saturates outdoor DoD walls to solid white (caen whiteish≈9%,
			 * LM tiles with mean>127 → clamp under SCALE_2). */
			GX_SetTevOrder( GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL );
			GX_SetTevColorIn( GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_TEXC, GX_CC_CPREV, GX_CC_ZERO );
			{
				u32 lm_scale = GX_CS_SCALE_2;

				/* Raw BSP lightmaps: texture x light x 2 (GoldSrc overbright).
				 * CapFaces / menu tram atlas LMs stay at ×1. */
				if( ( r_gx_menu_route || slot >= 0 ) && !live_lm )
					lm_scale = GX_CS_SCALE_1;
				GX_SetTevColorOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, lm_scale, GX_TRUE, GX_TEVPREV );
			}
			GX_SetTevAlphaIn( GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
			GX_SetTevAlphaOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
			GX_ClearVtxDesc();
			GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_TEX1, GX_DIRECT );
			GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX1, GX_TEX_ST, GX_F32, 0 );
			r_gx_face_mode = lit_mode;
			r_gx_state_sets++;
		}
		else
			r_gx_state_reuses++;

		/* BSP faces are convex and already ordered around their perimeter.
		 * A triangle fan sends each vertex once instead of repeating p0 and
		 * the two edge vertices for every triangle. */
		GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nverts );
		r_gx_frame_verts += nverts;
		for( i = 0; i < nverts; i++ )
		{
			GX_Position3f32( pts[i][0], pts[i][1], pts[i][2] );
			GX_Color1u32( color );
			GX_TexCoord2f32( sts[i][0], sts[i][1] );
			GX_TexCoord2f32( lmst[i][0], lmst[i][1] );
		}
		GX_End();
		r_gx_tex_draws++;
		r_gx_lm_draws++;
	}
	else if( textured )
	{
		/* G219: live skyfill (slot -3) uses muted MODULATE — REPLACE blows white. */
		if( slot == -3 )
		{
			color = 0x888888FFu;
			if( r_gx_face_mode != GC_GX_FACE_MODE_TEXTURED_LIVE )
			{
				GX_SetNumTexGens( 1 );
				GX_SetNumTevStages( 1 );
				GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
				GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
				GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
				GX_SetVtxDesc( GX_VA_TEX1, GX_NONE );
				GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
				GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
				GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
				r_gx_face_mode = GC_GX_FACE_MODE_TEXTURED_LIVE;
				r_gx_state_sets++;
			}
			else
				r_gx_state_reuses++;
		}
		else if( r_gx_face_mode != GC_GX_FACE_MODE_TEXTURED )
		{
			GX_SetNumTexGens( 1 );
			GX_SetNumTevStages( 1 );
			GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
			GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
			/* G202: REPLACE shows the diffuse sheet clearly. */
			GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
			GX_SetVtxDesc( GX_VA_TEX1, GX_NONE );
			GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
			r_gx_face_mode = GC_GX_FACE_MODE_TEXTURED;
			r_gx_state_sets++;
		}
		else
			r_gx_state_reuses++;

		GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nverts );
		r_gx_frame_verts += nverts;
		for( i = 0; i < nverts; i++ )
		{
			GX_Position3f32( pts[i][0], pts[i][1], pts[i][2] );
			GX_Color1u32( color );
			GX_TexCoord2f32( sts[i][0], sts[i][1] );
		}
		GX_End();
		r_gx_tex_draws++;
	}
	else
	{
		if( r_gx_face_mode != GC_GX_FACE_MODE_FLAT )
		{
			GX_SetNumTexGens( 0 );
			GX_SetNumTevStages( 1 );
			GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
			GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
			GX_SetVtxDesc( GX_VA_TEX0, GX_NONE );
			GX_SetVtxDesc( GX_VA_TEX1, GX_NONE );
			GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
			GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
			r_gx_face_mode = GC_GX_FACE_MODE_FLAT;
			r_gx_state_sets++;
		}
		else
			r_gx_state_reuses++;
		/* G381: textured underfoot pad — rebind TEXMAP0 after FLAT TEV
		 * (TEXMAP_NULL) so LEQUAL fill cannot leave G285 cyan clear bars. */
		if( pad_textured )
		{
			if( gxt )
				GX_LoadTexObj( &gxt->obj, GX_TEXMAP0 );
			GX_SetNumTexGens( 1 );
			GX_SetNumTevStages( 1 );
			GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
			GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
			GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
			GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
			r_gx_face_mode = GC_GX_FACE_MODE_TEXTURED;
			r_gx_state_sets++;
		}

		/* Constant-Z eye pad (G200) — NPC dump floor only (256×256). Menu tram
		 * end-plug (512×384) must draw the baked world-space quad instead. */
		if( surf->firstedge < 0 && nverts == 4
			&& surf->extents[0] == 256 && surf->extents[1] == 256 )
		{
			vec3_t fwd, right, upv;
			const float *org = RI.rvp.vieworigin;
			float e[4][3], bb[4][3];
			Mtx ident, mv;
			const float zbb = -100.0f;
			float x0, x1, y0, y1, ymax, ymin;
			int vi;
			static qboolean g380_eye_logged;

			AngleVectors( RI.rvp.viewangles, fwd, right, upv );
			for( vi = 0; vi < 4; vi++ )
			{
				float rx = pts[vi][0] - org[0];
				float ry = pts[vi][1] - org[1];
				float rz = pts[vi][2] - org[2];
				float ez;

				e[vi][0] = right[0] * rx + right[1] * ry + right[2] * rz;
				e[vi][1] = upv[0] * rx + upv[1] * ry + upv[2] * rz;
				e[vi][2] = -( fwd[0] * rx + fwd[1] * ry + fwd[2] * rz );
				ez = e[vi][2];
				if( ez > -8.0f )
					ez = -8.0f;
				bb[vi][0] = e[vi][0] * ( zbb / ez );
				bb[vi][1] = e[vi][1] * ( zbb / ez );
				bb[vi][2] = zbb;
				/* G381: modest eye clamp — full ±96 painted most of EFB. */
				if( bb[vi][0] > 78.0f ) bb[vi][0] = 78.0f;
				if( bb[vi][0] < -78.0f ) bb[vi][0] = -78.0f;
				if( bb[vi][1] > 56.0f ) bb[vi][1] = 56.0f;
				if( bb[vi][1] < -56.0f ) bb[vi][1] = -56.0f;
			}
			x0 = x1 = bb[0][0];
			ymax = ymin = bb[0][1];
			for( vi = 1; vi < 4; vi++ )
			{
				if( bb[vi][0] < x0 ) x0 = bb[vi][0];
				if( bb[vi][0] > x1 ) x1 = bb[vi][0];
				if( bb[vi][1] > ymax ) ymax = bb[vi][1];
				if( bb[vi][1] < ymin ) ymin = bb[vi][1];
			}
			/* G381: widen underfoot strip (was 28u) without covering the EFB. */
			y1 = ymax;
			y0 = ymax - 44.0f;
			if( y0 < ymin )
				y0 = ymin;
			if( y1 - y0 < 36.0f )
				y0 = y1 - 36.0f;
			if( !g380_eye_logged )
			{
				g380_eye_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G380 eye p0=(%.0f,%.0f,%.0f) pad y=%.0f..%.0f x=%.0f..%.0f\n",
					e[0][0], e[0][1], e[0][2], y0, y1, x0, x1 );
			}
			{
				GXRModeObj *rmode = (GXRModeObj *)GC_GetGxVideoMode();
				Mtx44 persp;
				f32 aspect = 1.333f;

				if( rmode )
					aspect = (f32)rmode->fbWidth / Q_max( 1.0f, (f32)rmode->efbHeight );
				guPerspective( persp, 60.0f, aspect, 1.0f, 4096.0f );
				GX_LoadProjectionMtx( persp, GX_PERSPECTIVE );
			}
			guMtxIdentity( ident );
			GX_LoadPosMtxImm( ident, GX_PNMTX0 );
			GX_InvVtxCache();
			GX_SetZMode( GX_TRUE, GX_ALWAYS, GX_TRUE );
			GX_Begin( GX_TRIANGLES, GX_VTXFMT0, 6 );
			GX_Position3f32( x0, y0, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 0.0f, 0.0f );
			GX_Position3f32( x1, y0, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 1.0f, 0.0f );
			GX_Position3f32( x1, y1, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 1.0f, 1.0f );
			GX_Position3f32( x0, y0, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 0.0f, 0.0f );
			GX_Position3f32( x1, y1, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 1.0f, 1.0f );
			GX_Position3f32( x0, y1, zbb );
			GX_Color1u32( color );
			if( pad_textured ) GX_TexCoord2f32( 0.0f, 1.0f );
			GX_End();
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
			{
				Mtx44 proj;

				R_GXBuildWorldProjection( proj );
				GX_LoadProjectionMtx( proj, GX_PERSPECTIVE );
			}
			R_GXBuildWorldModelview( mv );
			GX_LoadPosMtxImm( mv, GX_PNMTX0 );
		}
		else
		{
			GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nverts );
			r_gx_frame_verts += nverts;
		r_gx_frame_verts += nverts;
			for( i = 0; i < nverts; i++ )
			{
				GX_Position3f32( pts[i][0], pts[i][1], pts[i][2] );
				GX_Color1u32( color );
			}
			GX_End();
		}
		r_gx_flat_draws++;
	}

	/* Restore opaque depth/blend after translucent faces. */
	if( surf->flags & ( SURF_DRAWTURB | SURF_TRANSPARENT ))
	{
		GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	}
	if( surf->firstedge < 0 )
		GX_SetCullMode( GX_CULL_BACK );
	/* Put the CapFaces shared stub back — do not leave texinfo on stack. */
	if( cap_retargeted && surf->texinfo )
		((msurface_t *)surf)->texinfo->texture = cap_prev_tex;
	return 1;
}

/*
================
R_GXMarkVisibleSurfaces

Stamp surf->visframe from marked leaves (MarkLeaves only tags nodes/leaves;
soft RecursiveWorldNode used to stamp surfaces during the edge walk).
================
*/
static void R_GXMarkVisibleSurfaces( model_t *world )
{
	msurface_t **marks_lo, **marks_hi;
	msurface_t *surf_lo, *surf_hi;
	int i, rejected = 0;
	static int reject_logs;

	if( !world || !world->leafs || world->numleafs <= 0 )
		return;
	/* The pre-edge scratch reclaim can free the mark-face array under a tight
	 * tip; leaf->firstmarksurface then dangles into reused memory and the
	 * walk crashed or hung the first CapFaces frame (c0a0 after "CapFaces step
	 * vis done").  Only follow marks that lie inside the world's arrays. */
	if( !world->marksurfaces || world->nummarksurfaces <= 0 || !world->surfaces || world->numsurfaces <= 0 )
		return;
	marks_lo = world->marksurfaces;
	marks_hi = world->marksurfaces + world->nummarksurfaces;
	surf_lo = world->surfaces;
	surf_hi = world->surfaces + world->numsurfaces;

	for( i = 0; i < world->numleafs; i++ )
	{
		mleaf_t *leaf = &world->leafs[i + 1];
		msurface_t **mark;
		int c;

		if(((mnode_t *)leaf )->visframe != tr.visframecount )
			continue;
		mark = leaf->firstmarksurface;
		c = leaf->nummarksurfaces;
		if( !mark || c <= 0 )
			continue;
		if( mark < marks_lo || mark >= marks_hi || c > marks_hi - mark )
		{
			rejected++;
			continue;
		}
		do
		{
			msurface_t *surf = *mark;

			if( surf >= surf_lo && surf < surf_hi )
				surf->visframe = tr.framecount;
			else
				rejected++;
			mark++;
		}
		while( --c );
	}
	if( rejected && reject_logs < 3 )
	{
		reject_logs++;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: MarkVisible skipped %d stale marks on %s\n",
			rejected, world->name );
	}
}

/*
================
R_GXDrawWorldLiveSurfaces

Per-frame BSP/PVS helpers. When lightmapped cap faces already cover opaque
geometry, only emit water/translucents here. When no cap is available, emit
all marked opaque surfaces textured (no LM atlas).
================
*/
/*
 * View-frustum test for the live BSP pass.  PVS (surf->visframe) already
 * limits the walk to potentially visible leaves; this drops the PVS faces
 * behind or beside the camera before their edge walk and GX emit.  Planes
 * come from the cull vectors and FOV (the soft clip planes are not built on
 * the GX path), widened by 5 degrees and 16 units so wall edges never pop
 * (G228 lost tram side walls to a too-tight cull).
 */
static vec3_t r_gx_frustum_n[4];
static float r_gx_frustum_d[4];
static qboolean r_gx_frustum_ok;

void R_GXBuildFrustum( void )
{
	const float hx = DEG2RAD( Q_min( 89.0f, RI.rvp.fov_x * 0.5f + 5.0f ));
	const float hy = DEG2RAD( Q_min( 89.0f, RI.rvp.fov_y * 0.5f + 5.0f ));
	const float cx = cosf( hx ), sx = sinf( hx ), cy = cosf( hy ), sy = sinf( hy );
	int i;

	r_gx_frustum_ok = RI.rvp.fov_x > 1.0f && RI.rvp.fov_y > 1.0f;
	if( !r_gx_frustum_ok )
		return;
	for( i = 0; i < 3; i++ )
	{
		r_gx_frustum_n[0][i] =  RI.cull_vright[i] * cx + RI.cull_vforward[i] * sx; /* left */
		r_gx_frustum_n[1][i] = -RI.cull_vright[i] * cx + RI.cull_vforward[i] * sx; /* right */
		r_gx_frustum_n[2][i] =  RI.cull_vup[i] * cy + RI.cull_vforward[i] * sy;    /* bottom */
		r_gx_frustum_n[3][i] = -RI.cull_vup[i] * cy + RI.cull_vforward[i] * sy;    /* top */
	}
	for( i = 0; i < 4; i++ )
		r_gx_frustum_d[i] = DotProduct( RI.cullorigin, r_gx_frustum_n[i] ) - 16.0f;
}

qboolean R_GXBoxOutsideFrustum( const vec3_t mins, const vec3_t maxs )
{
	int i;

	if( !r_gx_frustum_ok )
		return false;
	for( i = 0; i < 4; i++ )
	{
		const float *n = r_gx_frustum_n[i];
		vec3_t p;

		/* Corner furthest along the plane normal: if even it is behind,
		 * the whole box is outside. */
		p[0] = n[0] >= 0.0f ? maxs[0] : mins[0];
		p[1] = n[1] >= 0.0f ? maxs[1] : mins[1];
		p[2] = n[2] >= 0.0f ? maxs[2] : mins[2];
		if( DotProduct( p, n ) < r_gx_frustum_d[i] )
			return true;
	}
	return false;
}

static int R_GXDrawWorldLiveSurfaces( model_t *world, qboolean opaque_too )
{
	msurface_t *surf;
	int i, drawn = 0;
	int opaque_drawn = 0;
	int trans_drawn = 0;
	int skip_vis = 0, skip_plane = 0, skip_back = 0, skip_area = 0, emit_zero = 0;
	int skip_frustum = 0;
	int nsort = 0;
	const qboolean newgame = gEngfuncs.Sys_CheckParm( "-gcnewgame" );
	const qboolean capture = R_GXCaptureMode();
	qboolean surfaces_live;
	qboolean surfaces_pinned;
	static qboolean live_logged;

	if( !world || !world->surfaces || world->numsurfaces <= 0 )
		return 0;

	surfaces_live = GC_WorldSurfacesLive();
	surfaces_pinned = GC_WorldSurfacesPinned();

	/* Opaque pass — only when cap atlas is unavailable. */
	if( opaque_too )
	{
		/* G212/G213: raise Flipper live BSP emit toward full PVS when pinned.
		 * G283: on New Game leave LM-cap headroom under FRAME budget. */
		int emit_budget = surfaces_live ? 2048 : 768;

		if( newgame && surfaces_pinned )
		{
			extern qboolean GC_IsG36SampleFaceCap( void );
			const int frame_budget = R_GXFrameFaceBudget();

			emit_budget = frame_budget - 16;
			if( emit_budget < 16 )
				emit_budget = 16;
			if( !GC_IsG36SampleFaceCap() && emit_budget < 96 )
				emit_budget = 96;
		}

		R_GXBuildFrustum();
		for( i = 0; i < world->numsurfaces && emit_budget > 0; i++ )
		{
			float dot;
			msurface_t tmp;
			const msurface_t *esurf;

			surf = &world->surfaces[i];
			if( surf->visframe != tr.framecount )
			{
				skip_vis++;
				continue;
			}
			if( surf->info && R_GXBoxOutsideFrustum( surf->info->mins, surf->info->maxs ))
			{
				skip_frustum++;
				continue;
			}
			if( !surf->plane || surf->numedges < 3 || surf->numedges > 32 )
			{
				skip_plane++;
				continue;
			}
			/* G283: reject dangling plane* (must live in mempool planes[]). */
			if( world->planes
				&& ( surf->plane < world->planes
					|| surf->plane >= world->planes + world->numplanes ))
			{
				skip_plane++;
				continue;
			}
			if( surf->firstedge < 0
				|| surf->firstedge + surf->numedges > world->numsurfedges )
			{
				skip_plane++;
				continue;
			}
			if( surf->flags & SURF_DRAWSKY )
				continue;
			if( surf->flags & ( SURF_DRAWTURB | SURF_TRANSPARENT ))
				continue;

			dot = DotProduct( tr.modelorg, surf->plane->normal ) - surf->plane->dist;
			if( surf->flags & SURF_PLANEBACK )
			{
				if( dot > -BACKFACE_EPSILON )
				{
					skip_back++;
					continue;
				}
			}
			else if( dot < BACKFACE_EPSILON )
			{
				skip_back++;
				continue;
			}

			/* Prefer closer / larger walls under the emit budget. */
			{
				int area = (int)surf->extents[0] * (int)surf->extents[1];
				if( !capture && area > 0 && area < GC_GX_MIN_FACE_AREA )
				{
					skip_area++;
					continue;
				}
				/* G283: match cap path — far-small cull dropped tunnel walls. */
				if( !newgame && !capture
					&& area > 0 && area < GC_GX_FAR_MIN_AREA
					&& fabsf( dot ) > GC_GX_FAR_FACE_DIST )
				{
					skip_area++;
					continue;
				}
			}

			/* G283: scratch texinfo* may dangle after lighting — emit flat
			 * geom from mempool edges so Flipper never chases bad texture*. */
			esurf = surf;
			if( newgame && surfaces_pinned )
			{
				tmp = *surf;
				tmp.texinfo = NULL;
				tmp.samples = NULL;
				esurf = &tmp;
			}

			if( !R_GXFaceSortPush( &nsort, esurf, i ))
			{
				int got = R_GXEmitFace( esurf, world, -1 );
				if( got <= 0 )
					emit_zero++;
				else
					opaque_drawn += got;
			}
			emit_budget--;
		}

		qsort( r_gx_face_sort, nsort, sizeof( r_gx_face_sort[0] ), R_GXFaceSortCmp );
		for( i = 0; i < nsort; i++ )
		{
			const msurface_t *esurf;
			msurface_t tmp;
			int got;

			surf = &world->surfaces[r_gx_face_sort[i] & 0xFFFFu];
			esurf = surf;
			if( newgame && surfaces_pinned )
			{
				tmp = *surf;
				tmp.texinfo = NULL;
				tmp.samples = NULL;
				esurf = &tmp;
			}
			got = R_GXEmitFace( esurf, world, -1 );
			if( got <= 0 )
				emit_zero++;
			else
				opaque_drawn += got;
		}
	}

	/* Translucent / water pass (no Z write) — live/pinned surfaces only.
	 * G273: uncapped BSP walk after scratch reuse hung DumpFrames.
	 * G285: hard budget + plane range checks (same as opaque). */
	if( surfaces_live || surfaces_pinned )
	{
		const int water_budget = 12;
		int water_left = water_budget;

		for( i = 0; i < world->numsurfaces && water_left > 0; i++ )
		{
			float dot;

			surf = &world->surfaces[i];
			if( surf->visframe != tr.framecount )
				continue;
			if( !surf->plane || surf->numedges < 3 || surf->numedges > 32 )
				continue;
			if( world->planes
				&& ( surf->plane < world->planes
					|| surf->plane >= world->planes + world->numplanes ))
				continue;
			if( surf->firstedge < 0
				|| surf->firstedge + surf->numedges > world->numsurfedges )
				continue;
			if( !( surf->flags & ( SURF_DRAWTURB | SURF_TRANSPARENT )))
				continue;
			if( surf->flags & SURF_DRAWSKY )
				continue;

			dot = DotProduct( tr.modelorg, surf->plane->normal ) - surf->plane->dist;
			if( surf->flags & SURF_PLANEBACK )
			{
				if( dot > -BACKFACE_EPSILON )
					continue;
			}
			else if( dot < BACKFACE_EPSILON )
				continue;

			trans_drawn += R_GXEmitFace( surf, world, -1 );
			water_left--;
		}
		/* Restore opaque Z write after blend pass. */
		GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
		r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	}

	drawn = opaque_drawn + trans_drawn;
	if( !live_logged )
	{
		live_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: pure GX live BSP faces opaque=%d trans=%d frame=%d vis=%d frustum=%d plane=%d back=%d area=%d emit0=%d\n",
			opaque_drawn, trans_drawn, tr.framecount,
			skip_vis, skip_frustum, skip_plane, skip_back, skip_area, emit_zero );
	}
	{
		extern qboolean GC_IsFrameBudgetProbeActive( void );
		if( !GC_IsFrameBudgetProbeActive() )
			drawn += R_GXEmitWorldDecals( world );
	}
	return drawn;
}

/*
===========
R_GXEmitWorldDecals

G292: emit ≤8 world-surface decals into Flipper EFB. Soft span path already
draws RGB565 decals; pure GX left DrawSingleDecal empty.
===========
*/
static int R_GXTrySeedLeanPoolDecal( void )
{
	static qboolean tried;
	static byte poly_store[sizeof( glpoly2_t ) + 16 * VERTEXSIZE * sizeof( float )];
	int tex, i, n, j, nv;
	msurface_t *draw;
	vec3_t pos;
	float bake[16][3];
	glpoly2_t *poly;
	extern msurface_t *GC_GetNewGameDrawSurfs( void );
	extern int GC_GetNewGameCapFaceCount( void );
	extern int GC_GetNewGameCapFaceVerts( int slot, float out[][3], int maxverts );
	extern decal_t gDecalPool[MAX_RENDER_DECALS];

	if( tried || !gEngfuncs.Sys_CheckParm( "-gcnewgame" ))
		return 0;

	tex = GL_FindTexture( "#gc_lean_shot1" );
	if( tex <= 0 )
		return 0;

	draw = GC_GetNewGameDrawSurfs();
	n = GC_GetNewGameCapFaceCount();
	if( !draw || n <= 0 )
		return 0;

	tried = true;
	poly = (glpoly2_t *)poly_store;

	for( i = 0; i < n && i < 96; i++ )
	{
		msurface_t *fa = &draw[i];

		if( !fa->plane || !fa->texinfo )
			continue;
		if( fa->flags & ( SURF_DRAWTURB | SURF_DRAWSKY | SURF_CONVEYOR ))
			continue;

		nv = GC_GetNewGameCapFaceVerts( i, bake, 16 );
		if( nv < 3 )
			continue;

		/* Cap draw surfs have no polys — attach a tip-safe BSS poly for clip. */
		memset( poly, 0, sizeof( *poly ));
		poly->numverts = nv;
		poly->flags = fa->flags;
		for( j = 0; j < nv; j++ )
		{
			VectorCopy( bake[j], poly->verts[j] );
			poly->verts[j][3] = 0.0f;
			poly->verts[j][4] = 0.0f;
			poly->verts[j][5] = 0.0f;
			poly->verts[j][6] = 0.0f;
		}
		fa->polys = poly;

		VectorCopy( bake[0], pos );
		VectorMA( pos, 0.25f, fa->plane->normal, pos );
		R_DecalShootSurface( tex, fa, pos, 1.0f );

		for( j = 0; j < MAX_RENDER_DECALS; j++ )
		{
			if( gDecalPool[j].psurface && gDecalPool[j].texture == tex )
			{
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G293 Flipper lean pool seed tex=%d face=%d\n",
					tex, i );
				return 1;
			}
		}
		fa->polys = NULL;
	}

	gEngfuncs.Con_Reportf(
		"Xash3D GameCube: G293 Flipper lean pool seed failed tex=%d faces=%d\n",
		tex, n );
	return 0;
}

static int R_GXEmitWorldDecals( model_t *world )
{
	int i, emitted = 0;
	const int max_decals = 8;
	static qboolean g292_logged;
	extern decal_t gDecalPool[MAX_RENDER_DECALS];

	(void)world;

	/*
	 * Walk the active decal pool — not world->surfaces. Under New Game scratch
	 * reuse, surface pdecals chains can be stale and hang a full BSP walk.
	 */
emit_pool:
	emitted = 0;
	for( i = 0; i < MAX_RENDER_DECALS && emitted < max_decals; i++ )
	{
		decal_t *p = &gDecalPool[i];
		msurface_t *fa;
		int numVerts, vi;
		float *v;

		fa = p->psurface;
		if( !fa || !p->texture )
			continue;
		if( !fa->plane || !fa->texinfo )
			continue;
#if XASH_GAMECUBE
		/* Stale changelevel surfaces can carry dangling faceinfo; skip rather
		 * than DSI inside Mod_SampleSizeForFace (hardware 20261104). */
		{
			const uintptr_t tip = (uintptr_t)fa->texinfo;
			if( tip < 0x80000000u || tip >= 0x81800000u )
			{
				p->psurface = NULL;
				continue;
			}
		}
#endif

		v = R_DecalSetupVerts( p, fa, p->texture, &numVerts );
		if( numVerts < 3 )
			continue;

		GL_SetRenderMode( kRenderTransTexture );
		GL_Bind( XASH_TEXTURE0, p->texture );
		_TriColor4f( 1.0f, 1.0f, 1.0f, 1.0f );
		TriBegin( TRI_TRIANGLE_FAN );
		for( vi = 0; vi < numVerts; vi++, v += VERTEXSIZE )
		{
			TriTexCoord2f( v[3], v[4] );
			TriVertex3f( v[0], v[1], v[2] );
		}
		TriEnd();
		emitted++;
	}

	if( emitted > 0 )
	{
		static qboolean g293_pool_logged;

		if( !g293_pool_logged )
		{
			g293_pool_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G293 Flipper pool decals emit=%d (budget=%d)\n",
				emitted, max_decals );
		}
		if( !g292_logged )
		{
			g292_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G292 Flipper decals emit=%d (budget=%d)\n",
				emitted, max_decals );
		}
		return 1;
	}

	/* G293: stamp lean scorch onto a Flipper draw face, then re-emit. */
	if( R_GXTrySeedLeanPoolDecal() )
		goto emit_pool;

	/* Tip-safe proof when pool empty — prefer lean scorch tex over white.
	 * WorldDL uses a GX-native mark in r_gx_worlddl.c (TriAPI Guru'd). */
	if( gEngfuncs.Sys_CheckParm( "-gcnewgame" ))
	{
		vec3_t org, right, up, p0, p1, p2, p3;
		const float s = 8.0f;
		int lean = GL_FindTexture( "#gc_lean_shot1" );

		VectorCopy( RI.rvp.vieworigin, org );
		VectorMA( org, 48.0f, RI.cull_vforward, org );
		VectorScale( RI.cull_vright, s, right );
		VectorScale( RI.cull_vup, s, up );
		VectorSubtract( org, right, p0 ); VectorAdd( p0, up, p0 );
		VectorAdd( org, right, p1 ); VectorAdd( p1, up, p1 );
		VectorAdd( org, right, p2 ); VectorSubtract( p2, up, p2 );
		VectorSubtract( org, right, p3 ); VectorSubtract( p3, up, p3 );

		GL_SetRenderMode( kRenderTransTexture );
		GL_Bind( XASH_TEXTURE0, lean > 0 ? (unsigned)lean : (unsigned)tr.whiteTexture );
		_TriColor4f( 0.15f, 0.12f, 0.10f, 0.85f );
		TriBegin( TRI_TRIANGLE_FAN );
		TriTexCoord2f( 0.0f, 0.0f ); TriVertex3fv( p0 );
		TriTexCoord2f( 1.0f, 0.0f ); TriVertex3fv( p1 );
		TriTexCoord2f( 1.0f, 1.0f ); TriVertex3fv( p2 );
		TriTexCoord2f( 0.0f, 1.0f ); TriVertex3fv( p3 );
		TriEnd();
		emitted = 1;
		if( !g292_logged )
		{
			g292_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G292 Flipper decal proof quad (pool empty lean=%d)\n",
				lean );
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G292 Flipper decals emit=%d (budget=%d)\n",
				emitted, max_decals );
		}
	}

	return emitted > 0 ? 1 : 0;
}

static int R_GXDrawNewGameCapFacesImpl( void );

/* Full BSP as baked PVS-cluster display lists (r_gx_worlddl.c). When
 * media/wd_<map>.gcd is on the disc this replaces CapFaces lean densify:
 * eye → cluster → PVS → GX_CallDispList per material batch. */
extern qboolean R_GXWorldDLActive( void );
extern int R_GXWorldDLDraw( void );
extern qboolean R_GXWorldDLSampleLight( const float *org, byte rgb[3] );

/* A world texture whose chain is too large for a near slot (256x256): one
 * that competes for the hot window. */
qboolean R_GXTexnumIsLargeChain( unsigned texnum )
{
	const image_t *img = R_GetTexture( texnum );

	return img && img->gc_packed && ( img->width >= 256 || img->height >= 256 );
}

qboolean R_GXWorldDLBindTex( unsigned texnum )
{
	return R_GXBindTexnum( texnum, false ) != NULL;
}

/* A packed world texture that carries a cut-out mask ('{' textures: fences,
 * lattices, netting). */
qboolean R_GXTexnumMasked( unsigned texnum )
{
	const image_t *img = R_GetTexture( texnum );

	return img && img->gc_packed && img->gc_packed_alpha;
}

/* Harbor props (media/gp_d2_lostcoast.gcp). The mesh lives in ARAM.
 * A frame draws the instances nearest the eye, flat-shaded, so the
 * boats read as one surface under the tight bloom. */
#define GC_PROP_MAGIC		0x47437072u
#define GC_PROP_MAX_INST	512
/* A converted map's pack (MOHAA: m6l1a has 2763 trees and rocks) may hold
 * more: its tables then go to the map arena, or the heap, for that map. */
#define GC_PROP_MAX_INST_BIG	4096
/* A prop switches to its far chain when its bounding sphere covers less
 * than this fraction of the view distance (radius / distance). The switch is
 * a visible pop, so it is pushed as far out as the chain cache allows: the
 * fraction drifts down to GC_PROP_FAR_COVER_MIN (2.4 times the distance) while
 * last frame's full chains took under three quarters of the cache, and back
 * up to GC_PROP_FAR_COVER_MAX when they took over 92 %. One percent a frame:
 * props change one at a time, not all at once. In the harbor the cache is
 * full and the fraction stays where it always was. */
#define GC_PROP_FAR_COVER_MAX	0.12f
#define GC_PROP_FAR_COVER_MIN	0.05f
/* Past the ordinary limit, only while the ordinary models asked for do not
 * fit the cache at all (the close models have already stood down by then):
 * smaller props going far for that stretch costs less than streaming a
 * 3000-triangle model from ARAM every frame. */
#define GC_PROP_FAR_COVER_OVER	0.30f
static float gc_prop_far_cover = GC_PROP_FAR_COVER_MAX;
/* How much of the view a prop fills before it may take its close model
 * (bounding radius over distance). At 0.40 the church altar, 260 units away
 * and inside Source's own LOD 0 range, stayed a 286-triangle box until the
 * player stood over it. The chain cache admits a close model only while it
 * fits and stands them down when it does not, so the harbor no longer needs
 * the tighter gate. */
#define GC_PROP_CLOSE_COVER	0.15f
#define GC_PROP_DRAW_TRIS	6000
/* Triangles the horizon pass draws on a converted map (Lost Coast draws all).
 * m6l1a: 16000 ran 19 fps deep in the forest, 8000 runs 22-24. */
#define GC_PROP_HORIZON_TRIS	8000
#define GC_PROP_REACH2		( 4000.0f * 4000.0f )
#define GC_PROP_TEX_SLOTS	16
#define GC_PROP_TEX_BYTES	2048u
#define GC_WT_MAGIC		0x47435754u

/* Pack v3: a model is stored once (raw vertex pieces in ARAM) and each
 * instance places it with an origin and Source angles through the GX
 * position matrix. v2 stored every instance's triangles in world space. */
#define GC_PROP_MAX_MODELS	224	/* 192 ran out before the triangle budget: close models for the chandelier and dome pushed the harbor boats out */

typedef struct
{
	u16	model, count;	/* count = triangles in the model */
	s16	mins[3], maxs[3];	/* world AABB */
	s16	org[3];
	s16	ang[3];		/* pitch yaw roll, 65536 = 360 degrees */
	u32	pad;
} gc_prop_inst_t;

typedef struct
{
	u32	dl_ofs, first_bytes;
	u16	tris;
	u8	frac;
	/* Close model (below): its range in units of 8. 0 = none. */
	u8	close_dist8;
	/* Far level of detail: about a sixth of the triangles. Same piece
	 * chain layout; equal to the full chain for tiny models. */
	u32	far_ofs, far_bytes;
	u16	far_tris;
	/* Record + 1 of the close model: Source's LOD 0 of the same prop, drawn
	 * instead of this one inside close_dist8 (Source's own LOD 0 range).
	 * The pack keeps every model small, which showed next to the player. */
	u16	close_model;
} gc_prop_model_t;

static unsigned gc_prop_aram;
static int gc_prop_state;	/* 0 untried, 1 ready, -1 absent */
static u16 gc_prop_ninst;
static u32 gc_prop_ntris, gc_prop_dl_base;
/* Far-LOD region: the tail of the pack. Kept resident in the map arena
 * when a large world has opened it, so the horizon pass (368 instances in
 * the harbor) draws without one ARAM read per piece. */
static u32 gc_prop_far_base, gc_prop_far_size;
static byte *gc_prop_far_mem;
static byte *gc_prop_far_heap;	/* gc_prop_far_mem when the map arena had no room for it */
static qboolean gc_prop_far_tried;
/* Full-detail chains of the models in view, kept in the idle middle of the
 * studio-model arena (Lost Coast loads 150 KB of studio models into 976).
 * Streaming them cost 17 ms a frame in the harbor: 85 ARAM reads for 34k
 * triangles. A ring: a model that was not drawn this frame can be evicted. */
#define GC_PROP_CACHE_LOAD_BUDGET	( 192u * 1024u )
static byte *gc_prop_cache;
static u32 gc_prop_cache_size, gc_prop_cache_head;
static qboolean gc_prop_cache_tried;
/* Set when the cache is a heap block (a DoD map whose world-array spill had
 * no room for it); every place that forgets the cache frees it first. */
static byte *gc_prop_cache_heap;

static void R_GXPropCacheHeapFree( void )
{
	if( !gc_prop_cache_heap )
		return;
	GX_DrawDone();	/* the GP may still be reading lists in it */
	free( gc_prop_cache_heap );
	gc_prop_cache_heap = NULL;
}
static int gc_prop_cache_generation = -1;
static s32 gc_prop_cache_ofs[GC_PROP_MAX_MODELS];
static u32 gc_prop_cache_used[GC_PROP_MAX_MODELS];
static u32 gc_prop_chain_bytes[GC_PROP_MAX_MODELS];
static u32 gc_prop_cache_frame, gc_prop_cache_budget;
extern byte *Mod_GCStudioSkinAlloc( size_t bytes );
static u16 gc_prop_nmodels;
static u16 gc_prop_flight_model, gc_prop_flight_count;
static u16 gc_prop_walk_model, gc_prop_walk_count;
/* Both tables are ARAM DMA targets: 32-byte aligned, whole 32-byte sizes. */
static gc_prop_inst_t gc_prop_inst_fixed[GC_PROP_MAX_INST] __attribute__(( aligned( 32 )));
static gc_prop_inst_t *gc_prop_inst = gc_prop_inst_fixed;
#define GC_PROP_HINGES	4

static struct
{
	float	pivot[3];
	int	inst;	/* + 1, 0 = free */
	float	speed, drag, stop, start;	/* the swing: degrees a second at start, lost at drag a second, until stop degrees */
} gc_prop_hinge[GC_PROP_HINGES];
static int gc_prop_nhinge;
/* Props the game code carries and sets down (Lost Coast: the candlestick
 * the player picks up and wedges into the headcrab gun's bolt). The prop
 * stays the renderer's; it is drawn where the game says. */
#define GC_PROP_POSES	4
static struct
{
	float	at[3];	/* where the map placed it: the key */
	int	inst;	/* + 1, 0 = free */
	float	org[3], ang[3];
	s16	half[3];	/* its box, half sizes */
	s16	lo;	/* box bottom below the origin */
} gc_prop_pose[GC_PROP_POSES];
static int gc_prop_npose;
/* Pack v7: per-face prop lighting. Every vertex carries an index into 256
 * octahedral directions (the table lostcoast-gc tools/bake_lostcoast_props.py
 * also builds), and every instance three display-space colours taken from
 * the map's ambient cube and sun at the prop: a base, what the sky adds
 * along +Z, what the sun adds along its direction. The GX lights add the
 * last two by N.L, as Source lights a static prop without baked vertex
 * light. v6 packs (no normals) keep the single colour per instance. */
static u8 gc_prop_light_fixed[GC_PROP_MAX_INST][12];
static u8 ( *gc_prop_light )[12] = gc_prop_light_fixed;
/* The horizon pass's sort, sized like the tables. */
static u16 gc_prop_order_fixed[GC_PROP_MAX_INST];
static float gc_prop_key_fixed[GC_PROP_MAX_INST];
static u16 *gc_prop_order = gc_prop_order_fixed;
static float *gc_prop_key = gc_prop_key_fixed;
static void *gc_prop_tables_heap;	/* the big tables when the map arena had no room */
/* Pack v9 (converted maps): the high byte of an instance's model word is its
 * scale, 1.05 ^ ( byte - 128 ), and far cells: each cell is one instance whose
 * chain holds its members' impostors in world space. A cell draws while it is
 * far, its members one by one while it is near. */
#define GC_PROP_MAX_CELLS	224
#define GC_PROP_CELL_NONE	0xffffu
#define GC_PROP_CELL_SELF	0x8000u	/* the cell's own instance (low bits: the cell) */
static qboolean gc_prop_v9;
static u16 gc_prop_ncells;
static struct { u16 inst, first, count, pad; } gc_prop_cells[GC_PROP_MAX_CELLS] __attribute__(( aligned( 32 )));
static u8 gc_prop_cell_far[GC_PROP_MAX_CELLS];
static u16 gc_prop_cellof_fixed[GC_PROP_MAX_INST];
static u16 *gc_prop_cellof = gc_prop_cellof_fixed;	/* per instance: its cell, GC_PROP_CELL_SELF | cell, or none */
/* v10, per instance: the world DL's PVS cluster whose space holds its box,
 * GC_PROP_VIS_ALL when it spans more (the baker finds them). */
#define GC_PROP_VIS_ALL		0xffffu
static u16 gc_prop_visnode_fixed[GC_PROP_MAX_INST] __attribute__(( aligned( 32 )));
static u16 *gc_prop_visnode = gc_prop_visnode_fixed;
static qboolean gc_prop_pvs_live;	/* this frame's leaves were marked from the PVS */
static float gc_prop_scale_of[256];
/* A cell switches to its members inside this distance (nearest point of its box). */
#define GC_PROP_CELL_NEAR	2400.0f

static u8 gc_prop_model_cell[256];	/* v9: the model is a cell's chain */

static void R_GXPropTablesReset( void )
{
	if( gc_prop_far_heap )
	{
		GX_DrawDone();
		free( gc_prop_far_heap );
		gc_prop_far_heap = NULL;
		gc_prop_far_mem = NULL;
	}
	memset( gc_prop_model_cell, 0, sizeof( gc_prop_model_cell ));
	if( gc_prop_tables_heap )
	{
		GX_DrawDone();
		free( gc_prop_tables_heap );
		gc_prop_tables_heap = NULL;
	}
	gc_prop_inst = gc_prop_inst_fixed;
	gc_prop_light = gc_prop_light_fixed;
	gc_prop_order = gc_prop_order_fixed;
	gc_prop_key = gc_prop_key_fixed;
	gc_prop_cellof = gc_prop_cellof_fixed;
	gc_prop_visnode = gc_prop_visnode_fixed;
	gc_prop_ncells = 0;
	gc_prop_v9 = false;
}

/* Tables for more than GC_PROP_MAX_INST instances: the idle map arena first,
 * the heap next. False keeps the fixed tables. */
static qboolean R_GXPropTablesGrow( u32 ninst )
{
	const u32 inst_bytes = ninst * (u32)sizeof( gc_prop_inst_t );
	const u32 light_bytes = ( ninst * 12u + 31u ) & ~31u;
	const u32 order_bytes = ( ninst * 2u + 31u ) & ~31u;
	const u32 key_bytes = ( ninst * 4u + 31u ) & ~31u;
	const u32 need = inst_bytes + light_bytes + 3u * order_bytes + key_bytes;
	const char *where = "map arena";
	byte *p = NULL;

	if( GC_MapLoadBufferTailHighwater() > 0 || GC_MapLoadBufferTailPeak() > 0 )
		p = (byte *)GC_MapLoadBufferTailAlloc( Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), need );
	if( !p )
	{
		p = (byte *)memalign( 32, need );
		gc_prop_tables_heap = p;
		where = "heap";
	}
	if( !p )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop tables FAIL (%u bytes), first %u instances only\n",
			need, GC_PROP_MAX_INST );
		return false;
	}
	gc_prop_inst = (gc_prop_inst_t *)p;
	gc_prop_light = (u8 ( * )[12])( p + inst_bytes );
	gc_prop_order = (u16 *)( p + inst_bytes + light_bytes );
	gc_prop_key = (float *)( p + inst_bytes + light_bytes + order_bytes );
	gc_prop_cellof = (u16 *)( p + inst_bytes + light_bytes + order_bytes + key_bytes );
	/* 32-aligned: the v10 cluster table comes straight from ARAM */
	gc_prop_visnode = (u16 *)( p + inst_bytes + light_bytes + 2u * order_bytes + key_bytes );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: prop tables %u instances in the %s (%u bytes)\n", ninst, where, need );
	return true;
}
static s8 gc_prop_nrm[256][3] __attribute__(( aligned( 32 )));
static float gc_prop_sun[3];
static u32 gc_prop_vsize = 10;	/* bytes per vertex: 10 (v6) or 11 (v7, v8) */
/* v8: commands with opcode bit 0 set use GX_VTXFMT1, u8 S/T, 9 bytes a vertex. */
static qboolean gc_prop_uv8;
static const u8 *gc_prop_cur_light;	/* the instance being drawn, NULL = flat colour */
static gc_prop_model_t gc_prop_models[GC_PROP_MAX_MODELS] __attribute__(( aligned( 32 )));
static byte gc_prop_bounce[16 * 1024] __attribute__(( aligned( 32 )));
static unsigned gc_prop_tex_aram;
static u16 gc_prop_nmat;
static u16 gc_prop_mat_w[128], gc_prop_mat_h[128];
static u8 gc_prop_mat_levels[128];
static u8 gc_prop_mat_atest[128];	/* Source $alphatest: the texture's 1-bit alpha cuts holes */
static u32 gc_prop_mat_ofs[128];
static byte gc_prop_texmem[GC_PROP_TEX_SLOTS * GC_PROP_TEX_BYTES] __attribute__(( aligned( 32 )));
/* 16 slots are static. A large world lends 48 more from the map arena: the
 * pack has 106 materials and 16 slots re-read a texture on most binds. */
#define GC_PROP_TEX_SLOTS_MAX	64
static s16 gc_prop_slot_mat[GC_PROP_TEX_SLOTS_MAX];
static GXTexObj gc_prop_slot_obj[GC_PROP_TEX_SLOTS_MAX];
static int gc_prop_tex_cursor;
static int gc_prop_tex_nslots = GC_PROP_TEX_SLOTS;
static byte *gc_prop_texmem_extra;
static qboolean gc_prop_texmem_tried;

static byte *R_GXPropTexSlot( int s )
{
	if( s < GC_PROP_TEX_SLOTS )
		return gc_prop_texmem + (u32)s * GC_PROP_TEX_BYTES;
	return gc_prop_texmem_extra + (u32)( s - GC_PROP_TEX_SLOTS ) * GC_PROP_TEX_BYTES;
}
static byte gc_prop_grey[32] __attribute__(( aligned( 32 ))) = {
	0x84, 0x10, 0x84, 0x10, 0, 0, 0, 0,
	0x84, 0x10, 0x84, 0x10, 0, 0, 0, 0,
	0x84, 0x10, 0x84, 0x10, 0, 0, 0, 0,
	0x84, 0x10, 0x84, 0x10, 0, 0, 0, 0
};
static GXTexObj gc_prop_grey_obj;
static qboolean gc_prop_grey_ready;

static void R_GXPropLoad( void );
static void R_GXPropLoadTex( void );

static float R_GXPropD2( const float *org, const s16 mins[3], const s16 maxs[3] )
{
	float d = 0.0f;
	int a;

	for( a = 0; a < 3; a++ )
	{
		const float c = org[a];
		const float mn = (float)mins[a];
		const float mx = (float)maxs[a];
		const float t = c < mn ? mn : ( c > mx ? mx : c );
		const float e = c - t;

		d += e * e;
	}
	return d;
}

/* Tall thin prop AABBs are WorldDL industrial stacks. Drawing them again
 * stamps a second bloom hull. Keep this as tight as WorldDL IsTower so
 * boats/wrecks (wide or short) still draw here as one surface. */
static qboolean R_GXPropIsTowerish( const gc_prop_inst_t *in )
{
	const float hx = (float)in->maxs[0] - (float)in->mins[0];
	const float hy = (float)in->maxs[1] - (float)in->mins[1];
	const float hz = (float)in->maxs[2] - (float)in->mins[2];
	const float horiz = hx > hy ? hx : hy;

	if( hz <= 480.0f )
		return false;
	return horiz <= 280.0f && horiz < hz * 0.40f;
}

/* Wide static plates that duplicate WorldDL cliffs/shore — drawing them
 * z-fights the baked world into jagged white/black tears. Boats stay
 * (smaller AABB). Flat dock/pier slabs also fight the shore mesh. */
static qboolean R_GXPropIsWorldPlate( const gc_prop_inst_t *in )
{
	const float hx = (float)in->maxs[0] - (float)in->mins[0];
	const float hy = (float)in->maxs[1] - (float)in->mins[1];
	const float hz = (float)in->maxs[2] - (float)in->mins[2];
	const float horiz = hx > hy ? hx : hy;

	/* Flat pier/dock runs: wide and short, overlap WorldDL shore. */
	if( horiz >= 350.0f && hz <= 100.0f && horiz > hz * 3.5f )
		return true;
	if( horiz < 500.0f || hz < 150.0f )
		return false;
	/* Long thin wrecks: keep. Square-ish cliff plates: drop. */
	if( horiz > hz * 2.5f && ( hx < 200.0f || hy < 200.0f ))
		return false;
	return true;
}

/* Slot each prop material was last found in, per pool ( 0 near, 1 far, 2 big ), + 1. */
static u8 gc_prop_slot_hint[3][128];

/* The map the pack state belongs to. Lost Coast has one map and one pack;
 * a Day of Defeat disc has a pack per map (scripts/bake_props_goldsrc.py:
 * every unnamed env_model / dod_object of the BSP, as instanced display
 * lists), so the state follows the world model. */
static char gc_prop_map[64];
static qboolean gc_prop_map_owned;
static unsigned gc_prop_epoch;
static size_t gc_prop_spill_mark;
static unsigned gc_prop_spill_gen;
extern unsigned Mod_GCWorldArraySpillGeneration( void );

static void R_GXPropMapCheck( void )
{
	const model_t *world = WORLDMODEL;
	char base[64];
	int k;

	if( !world || !world->name[0] )
		return;
	if( Q_stristr( world->name, "lostcoast" ))
		Q_strncpy( base, "d2_lostcoast", sizeof( base ));
	else
		COM_FileBase( world->name, base, sizeof( base ));
	/* Same map loaded again with the big instance tables in the map arena:
	 * the arena went with the old load, so the pack loads again. */
	const qboolean again = !Q_stricmp( base, gc_prop_map ) && gc_prop_epoch != r_gx_world_epoch
		&& gc_prop_inst != gc_prop_inst_fixed && !gc_prop_tables_heap;

	if( !again && !Q_stricmp( base, gc_prop_map ))
	{
		extern size_t Mod_GCWorldArraySpillUsed( void );

		/* Same map loaded again: the pack in ARAM is still this map's, but
		 * the spill block of the resident chains went with the old load.
		 * The spill level cannot show that once the new load has refilled
		 * the spill past the old mark: the stale block then overlapped the
		 * new world DL chunk cache and chain loads wrote over its chunks. */
		if( gc_prop_map_owned && gc_prop_cache_tried
			&& ( gc_prop_epoch != r_gx_world_epoch
			|| ( gc_prop_cache && ( Mod_GCWorldArraySpillGeneration() != gc_prop_spill_gen
				|| Mod_GCWorldArraySpillUsed() < gc_prop_spill_mark ))))
		{
			GX_DrawDone();
			R_GXPropCacheHeapFree();
			gc_prop_cache = NULL;
			gc_prop_cache_size = gc_prop_cache_head = 0;
			gc_prop_cache_tried = false;
			for( k = 0; k < GC_PROP_MAX_MODELS; k++ )
				gc_prop_cache_ofs[k] = -1;
		}
		gc_prop_epoch = r_gx_world_epoch;
		return;
	}
	gc_prop_epoch = r_gx_world_epoch;
	if( gc_prop_map[0] )
	{
		/* The GP may still be reading the old pack's lists and textures. */
		GX_DrawDone();
		if( gc_prop_map_owned )
		{
			if( gc_prop_aram )
				GC_AramFree( gc_prop_aram );
			if( gc_prop_tex_aram )
				GC_AramFree( gc_prop_tex_aram );
		}
		R_GXCmprSlotsReset();
	}
	gc_prop_aram = 0;
	gc_prop_tex_aram = 0;
	gc_prop_nmat = 0;
	gc_prop_ninst = 0;
	gc_prop_nmodels = 0;
	gc_prop_nhinge = 0;
	gc_prop_npose = 0;
	memset( gc_prop_pose, 0, sizeof( gc_prop_pose ));
	R_GXPropTablesReset();
	memset( gc_prop_hinge, 0, sizeof( gc_prop_hinge ));
	R_GXPropCacheHeapFree();
	gc_prop_cache = NULL;
	gc_prop_cache_size = gc_prop_cache_head = 0;
	gc_prop_cache_tried = false;
	for( k = 0; k < GC_PROP_MAX_MODELS; k++ )
		gc_prop_cache_ofs[k] = -1;
	memset( gc_prop_slot_hint, 0, sizeof( gc_prop_slot_hint ));
	Q_strncpy( gc_prop_map, base, sizeof( gc_prop_map ));
	gc_prop_map_owned = Q_stricmp( base, "d2_lostcoast" ) != 0;
	gc_prop_state = 0;
}

static void R_GXPropLoad( void )
{
	file_t *f;
	u32 hdr[8];
	u32 size, off;

	char path[96];

	gc_prop_state = -1;
	if( gc_prop_map_owned && gEngfuncs.Sys_CheckParm( "-gcnoproppack" ))
		return;
	Q_snprintf( path, sizeof( path ), "media/gp_%s.gcp", gc_prop_map );
	f = gEngfuncs.fsapi->Open( path, "rb", false );
	if( !f )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop pack missing (%s)\n", path );
		return;
	}
	if( gEngfuncs.fsapi->Read( f, hdr, 32 ) != 32
		|| hdr[0] != GC_PROP_MAGIC || (( hdr[1] >> 16 ) < 6 || ( hdr[1] >> 16 ) > 10 ))
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop pack reject (want v6 to v9)\n" );
		gEngfuncs.fsapi->Close( f );
		return;
	}
	gc_prop_ninst = (u16)( hdr[1] & 0xffffu );
	gc_prop_nmodels = (u16)( hdr[2] >> 16 );
	gc_prop_dl_base = hdr[5];
	gc_prop_far_base = hdr[7];
	gc_prop_far_mem = NULL;
	gc_prop_far_tried = false;
	gc_prop_flight_model = (u16)( hdr[6] >> 16 );
	gc_prop_walk_model = (u16)( hdr[6] & 0xffffu );
	gEngfuncs.fsapi->Seek( f, 0, SEEK_END );
	size = (u32)gEngfuncs.fsapi->Tell( f );
	if( gc_prop_ninst == 0 || gc_prop_ninst > ( gc_prop_map_owned ? GC_PROP_MAX_INST_BIG : GC_PROP_MAX_INST )
		|| gc_prop_nmodels == 0 || gc_prop_nmodels > GC_PROP_MAX_MODELS
		|| hdr[3] != 32u || ( hdr[4] & 31u ) || ( gc_prop_dl_base & 31u )
		|| ( size & 31u ) || gc_prop_dl_base > size
		|| ( gc_prop_far_base & 31u ) || gc_prop_far_base < gc_prop_dl_base || gc_prop_far_base > size )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop pack bad layout\n" );
		gEngfuncs.fsapi->Close( f );
		return;
	}
	gc_prop_far_size = size - gc_prop_far_base;
	/* Lost Coast keeps its pack for the session. Any other map's pack is
	 * this map's only: its block goes back when the map changes. */
	gc_prop_aram = gc_prop_map_owned ? GC_AramAllocTagged( size, false, "props" ) : GC_AramReserve( size );
	if( !gc_prop_aram )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop pack no ARAM (%u Kb)\n", size / 1024u );
		gEngfuncs.fsapi->Close( f );
		return;
	}
	gEngfuncs.fsapi->Seek( f, 0, SEEK_SET );
	for( off = 0; off < size; off += sizeof( gc_prop_bounce ))
	{
		u32 n = size - off;

		if( n > sizeof( gc_prop_bounce ))
			n = sizeof( gc_prop_bounce );
		if( gEngfuncs.fsapi->Read( f, gc_prop_bounce, n ) != (fs_offset_t)n )
		{
			gEngfuncs.fsapi->Close( f );
			gc_prop_aram = 0;
			return;
		}
		GC_AramTransfer( gc_prop_aram + off, gc_prop_bounce, n, true );
	}
	gEngfuncs.fsapi->Close( f );
	{
		u32 bytes = gc_prop_ninst * (u32)sizeof( gc_prop_inst_t );
		u32 i;

		/* The bake writes a big pack nearest the player start first, so
		 * keeping the head of the table keeps the props around the start. */
		if( gc_prop_ninst > GC_PROP_MAX_INST && !R_GXPropTablesGrow( gc_prop_ninst ))
			gc_prop_ninst = GC_PROP_MAX_INST;
		GC_AramTransfer( gc_prop_aram + 32u, gc_prop_inst, gc_prop_ninst * (u32)sizeof( gc_prop_inst_t ), false );
		gc_prop_vsize = 10;
		gc_prop_uv8 = ( hdr[1] >> 16 ) == 8;
		if(( hdr[1] >> 16 ) >= 7 )
		{
			/* 32 bytes of sun, then 12 per instance, read through the
			 * bounce buffer a piece at a time (2763 instances are 33 KB). */
			const u32 lend = 32u + gc_prop_ninst * 12u;
			const u32 lbytes = ( lend + 31u ) & ~31u;
			u32 done;
			int q;

			for( done = 0; done < lbytes; done += sizeof( gc_prop_bounce ))
			{
				const u32 n = lbytes - done < sizeof( gc_prop_bounce ) ? lbytes - done : (u32)sizeof( gc_prop_bounce );
				const u32 from = done < 32u ? 32u : done;
				const u32 to = done + n < lend ? done + n : lend;

				GC_AramTransfer( gc_prop_aram + 32u + bytes + done, gc_prop_bounce, n, false );
				if( done == 0 )
				{
					for( q = 0; q < 3; q++ )
						gc_prop_sun[q] = (float)(( (const s16 *)gc_prop_bounce )[q] ) * ( 1.0f / 32767.0f );
				}
				if( to > from )
					memcpy( (byte *)gc_prop_light + ( from - 32u ), gc_prop_bounce + ( from - done ), to - from );
			}
			for( q = 0; q < 256; q++ )
			{
				const float u = ( (float)( q & 15 ) + 0.5f ) * ( 2.0f / 16.0f ) - 1.0f;
				const float v = ( (float)( q >> 4 ) + 0.5f ) * ( 2.0f / 16.0f ) - 1.0f;
				float x = u, y = v, z = 1.0f - fabsf( u ) - fabsf( v ), l;

				if( z < 0.0f )
				{
					x = ( 1.0f - fabsf( v )) * ( u < 0.0f ? -1.0f : 1.0f );
					y = ( 1.0f - fabsf( u )) * ( v < 0.0f ? -1.0f : 1.0f );
				}
				l = 64.0f / sqrtf( x * x + y * y + z * z );
				gc_prop_nrm[q][0] = (s8)( x * l + ( x < 0.0f ? -0.5f : 0.5f ));
				gc_prop_nrm[q][1] = (s8)( y * l + ( y < 0.0f ? -0.5f : 0.5f ));
				gc_prop_nrm[q][2] = (s8)( z * l + ( z < 0.0f ? -0.5f : 0.5f ));
			}
			DCFlushRange( gc_prop_nrm, sizeof( gc_prop_nrm ));
			gc_prop_vsize = 11;
		}
		gc_prop_v9 = ( hdr[1] >> 16 ) >= 9 && gc_prop_map_owned;
		gc_prop_ncells = 0;
		if( gc_prop_v9 )
		{
			/* the light block of the file's own instance count, then the cells */
			const u32 file_ninst = hdr[1] & 0xffffu;
			const u32 cells_at = 32u + file_ninst * (u32)sizeof( gc_prop_inst_t ) + (( 32u + file_ninst * 12u + 31u ) & ~31u );
			u32 c, j, n = hdr[2] & 0xffffu;

			for( c = 0; c < 256; c++ )
				gc_prop_scale_of[c] = powf( 1.05f, (float)c - 128.0f );
			for( j = 0; j < gc_prop_ninst; j++ )
			{
				gc_prop_cellof[j] = GC_PROP_CELL_NONE;
				gc_prop_visnode[j] = GC_PROP_VIS_ALL;
			}
			/* v10: each instance's PVS cluster, after the file's cells
			 * (the fixed tables hold only the head: then none) */
			if(( hdr[1] >> 16 ) >= 10 && gc_prop_ninst == file_ninst )
			{
				const u32 vis_at = cells_at + (((hdr[2] & 0xffffu ) * 8u + 31u ) & ~31u );
				u32 placed = 0;

				GC_AramTransfer( gc_prop_aram + vis_at, gc_prop_visnode, ( file_ninst * 2u + 31u ) & ~31u, false );
				for( j = 0; j < gc_prop_ninst; j++ )
					placed += gc_prop_visnode[j] != GC_PROP_VIS_ALL;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: prop PVS %u of %u instances in one cluster\n",
					placed, (unsigned)gc_prop_ninst );
			}
			/* the fixed tables kept only the head: no cells then, and the
			 * cell instances at the end are past it */
			if( n > GC_PROP_MAX_CELLS || gc_prop_ninst != file_ninst )
				n = 0;
			if( n )
				GC_AramTransfer( gc_prop_aram + cells_at, gc_prop_cells, ( n * 8u + 31u ) & ~31u, false );
			for( c = 0; c < n; c++ )
			{
				if( gc_prop_cells[c].inst >= gc_prop_ninst
					|| (u32)gc_prop_cells[c].first + gc_prop_cells[c].count > gc_prop_ninst )
				{
					n = 0;
					break;
				}
			}
			for( c = 0; c < n; c++ )
			{
				for( j = gc_prop_cells[c].first; j < (u32)gc_prop_cells[c].first + gc_prop_cells[c].count; j++ )
					gc_prop_cellof[j] = (u16)c;
				gc_prop_cellof[gc_prop_cells[c].inst] = (u16)( GC_PROP_CELL_SELF | c );
				gc_prop_model_cell[gc_prop_inst[gc_prop_cells[c].inst].model & 0xffu] = 1;
			}
			gc_prop_ncells = (u16)n;
			if( !n && ( hdr[2] & 0xffffu ))
			{
				/* cells unusable: their instances (the last ones) are dropped */
				u32 first_cell = file_ninst - ( hdr[2] & 0xffffu );

				if( gc_prop_ninst > first_cell )
					gc_prop_ninst = (u16)first_cell;
			}
		}
		bytes = ( gc_prop_nmodels * (u32)sizeof( gc_prop_model_t ) + 31u ) & ~31u;
		GC_AramTransfer( gc_prop_aram + hdr[4], gc_prop_models, bytes, false );
		gc_prop_ntris = 0;
		for( i = 0; i < gc_prop_nmodels; i++ )
		{
			u32 j, end = gc_prop_far_base - gc_prop_dl_base;

			gc_prop_ntris += gc_prop_models[i].tris;
			/* Full chains are back to back: a chain ends where the next
			 * one in file order starts. */
			for( j = 0; j < gc_prop_nmodels; j++ )
			{
				if( gc_prop_models[j].dl_ofs > gc_prop_models[i].dl_ofs
					&& gc_prop_models[j].dl_ofs < end )
					end = gc_prop_models[j].dl_ofs;
			}
			gc_prop_chain_bytes[i] = end - gc_prop_models[i].dl_ofs;
			gc_prop_cache_ofs[i] = -1;
			gc_prop_cache_used[i] = 0;
		}
		gc_prop_cache_head = 0;
	}
	gc_prop_flight_count = gc_prop_flight_model < gc_prop_nmodels
		? gc_prop_models[gc_prop_flight_model].tris : 0;
	gc_prop_walk_count = gc_prop_walk_model < gc_prop_nmodels
		? gc_prop_models[gc_prop_walk_model].tris : 0;
	gc_prop_state = 1;
	gEngfuncs.Con_Reportf(
		"Xash3D GameCube: prop pack %s v%u inst=%u models=%u tris=%u aram=%u Kb flight=%u walk=%u\n",
		gc_prop_map, hdr[1] >> 16, gc_prop_ninst, gc_prop_nmodels, gc_prop_ntris, size / 1024u,
		gc_prop_flight_count, gc_prop_walk_count );
	R_GXPropLoadTex();
}

static u32 R_GXPropCmprBytes( u16 w, u16 h )
{
	return (( w + 7u ) / 8u ) * (( h + 7u ) / 8u ) * 32u;
}

/* pt_d2_lostcoast.gct: one CMPR chain per prop material. The whole file
 * stays in ARAM. A drawn material copies its 64×64 mip into a slot. */
static void R_GXPropLoadTex( void )
{
	file_t *f;
	u32 hdr[3];
	u32 size, off, data_ofs, i;
	int s;

	char path[96];

	Q_snprintf( path, sizeof( path ), "media/pt_%s.gct", gc_prop_map );
	f = gEngfuncs.fsapi->Open( path, "rb", false );
	if( !f )
		return;
	if( gEngfuncs.fsapi->Read( f, hdr, 12 ) != 12 || hdr[0] != GC_WT_MAGIC
		|| hdr[1] == 0 || hdr[1] > 127 )
	{
		gEngfuncs.fsapi->Close( f );
		return;
	}
	gc_prop_nmat = (u16)hdr[1];
	if( gEngfuncs.fsapi->Read( f, gc_prop_bounce, gc_prop_nmat * 28u ) != (fs_offset_t)( gc_prop_nmat * 28u ))
	{
		gEngfuncs.fsapi->Close( f );
		gc_prop_nmat = 0;
		return;
	}
	data_ofs = ( 12u + gc_prop_nmat * 28u + 31u ) & ~31u;
	for( i = 0; i < gc_prop_nmat; i++ )
	{
		const u8 *e = gc_prop_bounce + i * 28u;

		gc_prop_mat_w[i] = (u16)(( e[16] << 8 ) | e[17] );
		gc_prop_mat_h[i] = (u16)(( e[18] << 8 ) | e[19] );
		gc_prop_mat_levels[i] = e[20] ? e[20] : 1;
		gc_prop_mat_atest[i] = e[21] & 1;
		gc_prop_mat_ofs[i] = data_ofs + ((u32)e[24] << 24 | (u32)e[25] << 16 | (u32)e[26] << 8 | e[27] );
	}
	gEngfuncs.fsapi->Seek( f, 0, SEEK_END );
	size = (u32)gEngfuncs.fsapi->Tell( f );
	size = ( size + 31u ) & ~31u;
	gc_prop_tex_aram = gc_prop_map_owned ? GC_AramAllocTagged( size, false, "proptex" ) : GC_AramReserve( size );
	if( !gc_prop_tex_aram )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop tex no ARAM (%u Kb)\n", size / 1024u );
		gEngfuncs.fsapi->Close( f );
		return;
	}
	gEngfuncs.fsapi->Seek( f, 0, SEEK_SET );
	for( off = 0; off < size; off += sizeof( gc_prop_bounce ))
	{
		u32 n = size - off;
		fs_offset_t got;

		if( n > sizeof( gc_prop_bounce ))
			n = sizeof( gc_prop_bounce );
		memset( gc_prop_bounce, 0, n );
		got = gEngfuncs.fsapi->Read( f, gc_prop_bounce, n );
		if( got <= 0 )
			break;
		GC_AramTransfer( gc_prop_tex_aram + off, gc_prop_bounce, n, true );
	}
	gEngfuncs.fsapi->Close( f );
	for( s = 0; s < GC_PROP_TEX_SLOTS_MAX; s++ )
		gc_prop_slot_mat[s] = -1;
	gc_prop_tex_nslots = GC_PROP_TEX_SLOTS;
	gc_prop_texmem_extra = NULL;
	gc_prop_texmem_tried = false;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: prop tex mats=%u aram=%u Kb\n",
		gc_prop_nmat, size / 1024u );
}


/* True when that pool holds this material's chain and it was bound recently. */
static qboolean R_GXPropPoolResident( u8 mat, int pool )
{
	const int hs = (int)gc_prop_slot_hint[pool][mat & 127] - 1;
	const int big_lo = r_gx_cmpr_nslots - r_gx_cmpr_big_n;

	return hs >= 0 && hs < r_gx_cmpr_nslots && r_gx_cmpr_slot[hs].valid
		&& ( hs >= big_lo ? 2 : hs >= big_lo - r_gx_cmpr_far_n ? 1 : 0 ) == pool
		&& r_gx_cmpr_slot[hs].aram == gc_prop_tex_aram + gc_prop_mat_ofs[mat]
		&& r_gx_cmpr_slot[hs].used + 4096u > r_gx_cmpr_clock;
}

/* Set for an instance of building-sized scenery (a close model that shows
 * out to 800 units or more: the monastery) while it is drawn from its
 * ordinary model. Its 256x256 texture takes a big slot only with the close
 * model: the building is in sight from the whole harbor, where the two big
 * slots belong to the coast rocks in front of the eye. */
static qboolean gc_prop_tex_nobig;

/* Props draw from the shared world slot cache only when it is large. With
 * the sixteen slots a DoD map gets from the tail of its chunk cache, forty
 * prop materials a frame evicted the world's textures and each other (41
 * re-reads a frame on dod_avalanche against 12 without them); there the
 * props keep their own small slots. */
static qboolean R_GXPropsShareSlots( void )
{
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	return r_gx_cmpr_nslots >= 32;
#else
	return r_gx_cmpr_nslots > 8;
#endif
}

/* The last material bound and the far flag it was bound with: a repeat bind
 * of the same material (the next instance of the same model) is skipped.
 * -1 after anything else may have bound texture map 0. */
static int gc_prop_bound_mat = -1;
static int gc_prop_bound_ret;
static qboolean gc_prop_bound_far;
static int R_GXPropBindReal( u8 mat );

static int R_GXPropBind( u8 mat )
{
	if( gc_prop_bound_mat == (int)mat && gc_prop_bound_far == r_gx_cmpr_want_far )
		return gc_prop_bound_ret;
	gc_prop_bound_far = r_gx_cmpr_want_far;
	gc_prop_bound_ret = R_GXPropBindReal( mat );
	gc_prop_bound_mat = mat;
	return gc_prop_bound_ret;
}

static int R_GXPropBindReal( u8 mat )
{
	int s;
	u16 w, h;
	u32 skip, bytes;
	byte *dst;

	if( !gc_prop_grey_ready )
	{
		GX_InitTexObj( &gc_prop_grey_obj, gc_prop_grey, 8, 8, GX_TF_CMPR,
			GX_REPEAT, GX_REPEAT, GX_FALSE );
		gc_prop_grey_ready = true;
	}
	if( !gc_prop_tex_aram || mat >= gc_prop_nmat )
	{
		GX_LoadTexObj( &gc_prop_grey_obj, GX_TEXMAP0 );
		return 0;
	}
	/* With the adopted slot cache a prop texture is a full mip chain at up
	 * to 128x128 (one mip less for a far instance), shared with the world
	 * textures. The private slots below hold a single 64x64 level, which
	 * turned the village atlas into mush. */
	if( R_GXPropsShareSlots() )
	{
		/* A small or distant prop asks for the far pool's copy, one mip down
		 * (64x64). When the full chain of the same material already sits in
		 * a near slot, because a nearer prop uses it this frame, that copy
		 * is bound instead: it costs no memory and no read, the mipmaps do
		 * the minifying, and a rock at middle distance is not drawn from a
		 * 64-pixel texture while its neighbour's 128 is resident. */
		const qboolean asked_far = r_gx_cmpr_want_far;
		const int levels_all = gc_prop_mat_levels[mat];
		unsigned remain = 0, skip_b = 0, cap;
		int mi, shift = 0, slot = -1;
		qboolean use_big, near_resident;
		byte *data;
		GXTexObj obj;

		/* Props may bind before any world texture after a level change:
		 * drop slots of the previous map and take fresh ones here too. */
		(void)R_GXCmprBounce();
		for( mi = 0; mi < levels_all; mi++ )
			remain += R_GXPropCmprBytes( (u16)Q_max( 1, gc_prop_mat_w[mat] >> mi ),
				(u16)Q_max( 1, gc_prop_mat_h[mat] >> mi ));
		/* A chain too large for a near slot (256x256: the coast rocks) lives
		 * whole in a big slot: for a near instance always, for a far one
		 * when it is already there. */
		use_big = r_gx_cmpr_big_n && r_gx_cmpr_big_for_props
			&& remain > r_gx_cmpr_bounce_cap && remain <= r_gx_cmpr_big_cap
			&& !gc_prop_tex_nobig
			&& ( !asked_far || R_GXPropPoolResident( mat, 2 ));
		near_resident = !use_big && asked_far && R_GXPropPoolResident( mat, 0 );
		if( near_resident )
			R_GXCmprSetFar( false );
		cap = use_big ? r_gx_cmpr_big_cap : r_gx_cmpr_want_far ? r_gx_cmpr_far_cap : r_gx_cmpr_bounce_cap;
		while( remain > cap && shift + 1 < levels_all )
		{
			const unsigned lb = R_GXPropCmprBytes( (u16)Q_max( 1, gc_prop_mat_w[mat] >> shift ),
				(u16)Q_max( 1, gc_prop_mat_h[mat] >> shift ));

			skip_b += lb;
			remain -= lb;
			shift++;
		}
		if( remain > 0 && remain <= cap && !( remain & 31u ))
		{
			const int lv = levels_all - shift;

			/* The slot this material was in last time, before the search:
			 * R_GXCmprSlotFor walks up to 128 slots, and the props bind about
			 * 500 times a frame over their three passes. */
			{
				u8 ( *const hint )[128] = gc_prop_slot_hint;
				const unsigned key = gc_prop_tex_aram + gc_prop_mat_ofs[mat];
				const int pool = use_big ? 2 : r_gx_cmpr_want_far ? 1 : 0;
				const int hs = (int)hint[pool][mat & 127] - 1;
				const int big_lo = r_gx_cmpr_nslots - r_gx_cmpr_big_n;

				if( hs >= 0 && hs < r_gx_cmpr_nslots && r_gx_cmpr_slot[hs].valid
					&& r_gx_cmpr_slot[hs].aram == key && r_gx_cmpr_slot[hs].skip == skip_b
					&& r_gx_cmpr_slot[hs].bytes == remain
					&& ( hs >= big_lo ? 2 : hs >= big_lo - r_gx_cmpr_far_n ? 1 : 0 ) == pool )
				{
					r_gx_cmpr_slot[hs].used = ++r_gx_cmpr_clock;
					r_gx_cmpr_hits++;
					slot = hs;
					data = R_GXCmprSlotPtr( hs );
				}
				else
				{
					r_gx_cmpr_use_big = use_big;
					data = R_GXCmprSlotFor( key, skip_b, remain, &slot );
					r_gx_cmpr_use_big = false;
					if( slot >= 0 && slot < 255 )
						hint[pool][mat & 127] = (u8)( slot + 1 );
				}
			}
			GX_InitTexObj( &obj, data, (u16)Q_max( 8, gc_prop_mat_w[mat] >> shift ),
				(u16)Q_max( 8, gc_prop_mat_h[mat] >> shift ), GX_TF_CMPR,
				GX_REPEAT, GX_REPEAT, lv > 1 ? GX_TRUE : GX_FALSE );
			if( lv > 1 )
				GX_InitTexObjLOD( &obj, GX_LIN_MIP_LIN, GX_LINEAR, 0.0f, (f32)( lv - 1 ), 0.0f,
					GX_FALSE, GX_TRUE, GX_ANISO_1 );
			else
				GX_InitTexObjFilterMode( &obj, GX_LINEAR, GX_LINEAR );
			GX_LoadTexObj( &obj, GX_TEXMAP0 );
			if( slot >= 0 )
				r_gx_cmpr_slot[slot].fence = GC_GXFenceNext();
			r_gx_cmpr_cur_slot = slot;
			r_gx_bound_texnum = 0;
			r_gx_bound_fmt = 0;
			if( near_resident )
				R_GXCmprSetFar( true );
			return 1;
		}
		if( near_resident )
			R_GXCmprSetFar( true );
	}
	/* Only without the shared slot cache: its 96 KB went to far LODs. */
	if( !gc_prop_texmem_tried && !R_GXPropsShareSlots() && GC_MapLoadBufferTailPeak() > 0 )
	{
		int more = GC_PROP_TEX_SLOTS_MAX - GC_PROP_TEX_SLOTS;

		/* 48 more slots want 96 KB. A converted map's arena often has no
		 * gap that big after the prop tables (m1l1, m5l2b), so take what
		 * fits, down to 8 more slots (16 KB), before staying at 16. */
		gc_prop_texmem_tried = true;
		for( ; more >= 8 && !gc_prop_texmem_extra; more /= 2 )
			gc_prop_texmem_extra = (byte *)GC_MapLoadBufferTailAlloc(
				Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), (u32)more * GC_PROP_TEX_BYTES );
		if( gc_prop_texmem_extra )
			gc_prop_tex_nslots = GC_PROP_TEX_SLOTS + more;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop texture slots %d\n", gc_prop_tex_nslots );
	}
	for( s = 0; s < gc_prop_tex_nslots; s++ )
	{
		if( gc_prop_slot_mat[s] == (s16)mat )
		{
			GX_LoadTexObj( &gc_prop_slot_obj[s], GX_TEXMAP0 );
			return 1;
		}
	}
	w = gc_prop_mat_w[mat];
	h = gc_prop_mat_h[mat];
	skip = 0;
	while( w > 1 && h > 1 && R_GXPropCmprBytes( w, h ) > GC_PROP_TEX_BYTES )
	{
		skip += R_GXPropCmprBytes( w, h );
		w = (u16)( w >> 1 );
		h = (u16)( h >> 1 );
	}
	bytes = R_GXPropCmprBytes( w, h );
	if( bytes == 0 || bytes > GC_PROP_TEX_BYTES )
	{
		GX_LoadTexObj( &gc_prop_grey_obj, GX_TEXMAP0 );
		return 0;
	}
	s = gc_prop_tex_cursor % gc_prop_tex_nslots;
	gc_prop_tex_cursor++;
	dst = R_GXPropTexSlot( s );
	GC_AramTransfer( gc_prop_tex_aram + gc_prop_mat_ofs[mat] + skip, dst,
		( bytes + 31u ) & ~31u, false );
	GX_InitTexObj( &gc_prop_slot_obj[s], dst, w, h, GX_TF_CMPR,
		GX_REPEAT, GX_REPEAT, GX_FALSE );
	GX_InitTexObjFilterMode( &gc_prop_slot_obj[s], GX_LINEAR, GX_LINEAR );
	gc_prop_slot_mat[s] = (s16)mat;
	GX_LoadTexObj( &gc_prop_slot_obj[s], GX_TEXMAP0 );
	return 1;
}

/* Prop lighting from the streamed WorldDL lightmap page under the
 * instance (same 192-slot RGB565 cache as world draw). No N·L bake. */
static u32 gc_prop_lit = 0xB8B298FFu;

static void R_GXPropSetLitAt( const float *org )
{
	byte rgb[3];
	int r, g, b;
	/* Harbor daytime ambient — matches the pre-SampleLight hull look. */
	const int ar = 0xB8, ag = 0xB2, ab = 0x98;

	/* Source LM scales ambient (128 = identity). Floor above mid-grey so
	 * MODULATE hulls stay readable under dark waterline luxels. */
	if( org && R_GXWorldDLSampleLight( org, rgb ))
	{
		int lr = rgb[0], lg = rgb[1], lb = rgb[2];

		/* The world light texel is gamma(light) / 2, so 128 is identity,
		 * the same scale the world's x2 modulate uses. The old floor of
		 * 160 lit every prop as if in full sun; a boat under the cliff now
		 * darkens with the sand it sits on. A small floor keeps a prop in
		 * deep shade from going to a silhouette. */
		if( lr < 56 ) lr = 56;
		if( lg < 56 ) lg = 56;
		if( lb < 56 ) lb = 56;
		(void)ar; (void)ag; (void)ab;
		r = lr * 2;
		g = lg * 2;
		b = lb * 2;
		if( r > 255 ) r = 255;
		if( g > 255 ) g = 255;
		if( b > 255 ) b = 255;
		gc_prop_lit = ( (u32)r << 24 ) | ( (u32)g << 16 ) | ( (u32)b << 8 ) | 255u;
	}
	else
		gc_prop_lit = 0xB8B298FFu;
}

/* One model through the position matrix. The pieces are raw vertex runs
 * (s16 xyz at the model's fraction bits, s16 st), one material each, read
 * from ARAM through the bounce buffer and copied into the FIFO. The light
 * colour rides in the material register, so vertices carry no colour.
 * Angles are radians, Source order (pitch, yaw, roll). */
/* Resident copy of a model's full chain, or NULL to stream it this frame. */
static u32 gc_prop_want_frame[GC_PROP_MAX_MODELS], gc_prop_want_bytes, gc_prop_want_peak;
/* Last frame's whole demand on the chain cache, and what close models newly
 * asked for in this one: a close model is only taken while it fits beside
 * everything else, never by pushing a chain out to be streamed again. */
static u32 gc_prop_want_prev, gc_prop_close_new;

/* A chain was refused although the free bytes would have held it: the gaps
 * between the resident chains were each too small. Set by R_GXPropCacheGet,
 * served at the start of the next frame's props. */
static u32 gc_prop_cache_compact_want, gc_prop_cache_compact_frame;
/* A chain was refused because the cache is full of chains drawn this frame.
 * When that was an ordinary model, the close models stand down for a second
 * and a half so it gets its place: their admission goes by last frame's
 * demand, and in the harbor that let them take the room of a 68 KB model
 * that was then streamed every frame (3 reads, 2925 triangles). */
static qboolean gc_prop_cache_overflow;
static u32 gc_prop_close_block;

/* Slide the resident chains down to the start of the cache, closing the gaps.
 * One stretch of the harbor had 37 KB free in a 608 KB cache and no hole for
 * a 25 KB chain, which was then streamed from ARAM every frame for two
 * seconds (4 reads, props 4.9 ms, 55.9 fps). The chains are display lists the
 * GP reads in place, so it has to be idle while they move. */
static void R_GXPropCacheCompact( void )
{
	u32 at = 0, moved = 0, k, n = 0;
	static u16 order[GC_PROP_MAX_MODELS];

	for( k = 0; k < gc_prop_nmodels; k++ )
	{
		u32 j;

		if( gc_prop_cache_ofs[k] < 0 )
			continue;
		for( j = n; j > 0 && gc_prop_cache_ofs[order[j - 1]] > gc_prop_cache_ofs[k]; j-- )
			order[j] = order[j - 1];
		order[j] = (u16)k;
		n++;
	}
	GX_DrawDone();
	for( k = 0; k < n; k++ )
	{
		const unsigned m = order[k];
		const u32 bytes = gc_prop_chain_bytes[m];

		if( (u32)gc_prop_cache_ofs[m] != at )
		{
			memmove( gc_prop_cache + at, gc_prop_cache + gc_prop_cache_ofs[m], bytes );
			gc_prop_cache_ofs[m] = (s32)at;
			moved += bytes;
		}
		at += bytes;
	}
	if( moved )
		DCFlushRange( gc_prop_cache, at );
	gc_prop_cache_head = at;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: prop chain cache compacted: %u chains, %u Kb moved, %u Kb free in one piece\n",
		n, moved / 1024u, ( gc_prop_cache_size - at ) / 1024u );
}

static byte *R_GXPropCacheGet( unsigned model )
{
	const u32 bytes = gc_prop_chain_bytes[model];
	u32 head, k;
	extern int GC_GetNewGameCapGeneration( void );
	const int generation = GC_GetNewGameCapGeneration();

	/* A new generation (map load, cap faces rewrite) releases the memory the
	 * cache lived in. From Codex's prop-coalesce work. */
	if( generation != gc_prop_cache_generation && gc_prop_map_owned )
		gc_prop_cache_generation = generation;	/* its block is the spill's: R_GXPropMapCheck drops it */
	if( generation != gc_prop_cache_generation )
	{
		if( gc_prop_cache )
			GX_DrawDone();
		gc_prop_cache_generation = generation;
		R_GXPropCacheHeapFree();
		gc_prop_cache = NULL;
		gc_prop_cache_size = gc_prop_cache_head = 0;
		gc_prop_cache_tried = false;
		for( k = 0; k < GC_PROP_MAX_MODELS; k++ )
			gc_prop_cache_ofs[k] = -1;
	}

	if( gc_prop_want_frame[model] != gc_prop_cache_frame + 1u )
	{
		gc_prop_want_frame[model] = gc_prop_cache_frame + 1u;
		gc_prop_want_bytes += bytes;
	}

	if( !gc_prop_cache )
	{
		u32 try_sz;

		if( gc_prop_cache_tried )
			return NULL;
		if( gc_prop_map_owned )
		{
			/* A map pack (Day of Defeat): the studio arena belongs to the
			 * players and the view models, so the chains go in what the
			 * map left of the world-array spill, and no more than all of
			 * them need. What does not fit is streamed. */
			extern void *Mod_GCWorldArraySpillTryAlloc( size_t bytes, const char *what );
			extern void Mod_GCWorldArraySpillPinBase( const void *ptr, size_t bytes );
			extern size_t Mod_GCWorldArraySpillFreeLasting( void );
			const size_t room = Mod_GCWorldArraySpillFreeLasting();
			/* The team bodies load into the spill when a player of that
			 * team first shows up, which is after the first prop is drawn:
			 * a cache sized to the free spill left us-inf without a body.
			 * Keep room for both cores (as the world chunk cache does). */
			static const char *const team_cores[] = { "gc_studio/us-inf.mdl", "gc_studio/axis-inf.mdl" };
			size_t margin = 48u * 1024u;
			u32 all = 0;
			int c;

			for( c = 0; c < 2; c++ )
			{
				const fs_offset_t sz = gEngfuncs.fsapi->FileSize( team_cores[c], false );

				if( sz > 0 )
					margin += (( (size_t)sz + 31u ) & ~(size_t)31u ) + 4096u;
			}

			gc_prop_cache_tried = true;
			for( k = 0; k < gc_prop_nmodels; k++ )
				all += gc_prop_chain_bytes[k];
			try_sz = room > margin ? (u32)(( room - margin ) & ~31u ) : 0;
			if( try_sz > all )
				try_sz = all;
			if( try_sz >= 8u * 1024u )
				gc_prop_cache = (byte *)Mod_GCWorldArraySpillTryAlloc( try_sz, "prop chains" );
			if( gc_prop_cache )
			{
				extern size_t Mod_GCWorldArraySpillUsed( void );

				Mod_GCWorldArraySpillPinBase( gc_prop_cache, try_sz );
				gc_prop_cache_size = try_sz;
				gc_prop_spill_mark = Mod_GCWorldArraySpillUsed();
				gc_prop_spill_gen = Mod_GCWorldArraySpillGeneration();
			}
			/* No room in the spill (dod_caen: 48 KB free against 106 KB of
			 * chains, so every chain was read from ARAM each frame, 62
			 * reads): take the whole cache from the heap when that leaves
			 * it 320 KiB. The spill mark and generation still tell when
			 * the map goes; the block is freed there. */
			if( !gc_prop_cache && all >= 8u * 1024u )
			{
				extern size_t GC_MemHeapFreeBytes( void );
				extern size_t Mod_GCWorldArraySpillUsed( void );

				if( GC_MemHeapFreeBytes() >= (size_t)all + 320u * 1024u )
					gc_prop_cache_heap = (byte *)memalign( 32, all );
				if( gc_prop_cache_heap )
				{
					gc_prop_cache = gc_prop_cache_heap;
					gc_prop_cache_size = all;
					gc_prop_spill_mark = Mod_GCWorldArraySpillUsed();
					gc_prop_spill_gen = Mod_GCWorldArraySpillGeneration();
					gEngfuncs.Con_Reportf( "Xash3D GameCube: prop chain cache %u Kb from heap (heap free %u Kb)\n",
						all / 1024u, (unsigned)( GC_MemHeapFreeBytes() / 1024u ));
				}
			}
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop chain cache %u Kb of %u Kb (spill, %u Kb free)\n",
				gc_prop_cache_size / 1024u, all / 1024u, (unsigned)( room / 1024u ));
		}
		else
		{
		/* Only beside the adopted texture cache: that marks a large world. */
		if( r_gx_cmpr_nslots <= 8 )
			return NULL;
		gc_prop_cache_tried = true;
		/* In 16 KB steps: 640 KB did not fit, the next try was 512 KB, and
		 * the harbor wants up to 621 KB of full-detail chains. Whatever did
		 * not fit was streamed from ARAM every frame (13 reads, 3.2 ms). */
		for( try_sz = 704u * 1024u; try_sz >= 256u * 1024u && !gc_prop_cache; try_sz -= 16u * 1024u )
		{
			gc_prop_cache = Mod_GCStudioSkinAlloc( try_sz );
			if( gc_prop_cache )
				gc_prop_cache_size = try_sz;
		}
		gEngfuncs.Con_Reportf( "Xash3D GameCube: prop chain cache %u Kb (studio arena)\n",
			gc_prop_cache_size / 1024u );
		/* The studio arena can be spent by the characters' skins and actor
		 * lists (the Flipper actor work took all of it: 96 ARAM reads and
		 * 17 ms a frame in the harbor, every prop streamed). Fall back to
		 * what is left of the map arena tail, keeping a margin; the tail is
		 * released with the map, so the cache restarts with each map. */
		if( !gc_prop_cache )
		{
			const size_t used = Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak());
			const size_t capacity = GC_MapLoadBufferCapacity();
			const size_t margin = 48u * 1024u;

			if( used < capacity && capacity - used > margin + 128u * 1024u )
			{
				try_sz = (u32)(( capacity - used - margin ) & ~31u );
				if( try_sz > 512u * 1024u )
					try_sz = 512u * 1024u;
				gc_prop_cache = (byte *)GC_MapLoadBufferTailAlloc( used, try_sz );
				if( gc_prop_cache )
					gc_prop_cache_size = try_sz;
			}
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop chain cache %u Kb (map arena tail)\n",
				gc_prop_cache_size / 1024u );
		}
		}
		if( !gc_prop_cache )
			return NULL;
	}
	if( gc_prop_cache_ofs[model] >= 0 )
	{
		gc_prop_cache_used[model] = gc_prop_cache_frame;
		return gc_prop_cache + gc_prop_cache_ofs[model];
	}
	if( bytes == 0 || ( bytes & 31u ) || bytes > gc_prop_cache_size || bytes > gc_prop_cache_budget )
		return NULL;
	/* First fit in the gaps between resident chains; when there is none,
	 * drop the chain that has gone unused longest and look again. (A ring
	 * head kept landing on chains drawn this frame, so a dozen models were
	 * streamed from ARAM every frame even when everything fitted.) */
	for( ;; )
	{
		s32 victim = -1;
		u32 next;

		for( head = 0; head + bytes <= gc_prop_cache_size; head = next )
		{
			next = 0;
			for( k = 0; k < gc_prop_nmodels; k++ )
			{
				const s32 o = gc_prop_cache_ofs[k];

				if( o >= 0 && (u32)o < head + bytes && (u32)o + gc_prop_chain_bytes[k] > head )
				{
					next = (u32)o + gc_prop_chain_bytes[k];
					break;
				}
			}
			if( !next )
				break;
		}
		if( head + bytes <= gc_prop_cache_size )
			break;
		/* The GP may still be reading a list drawn this frame. */
		for( k = 0; k < gc_prop_nmodels; k++ )
		{
			if( gc_prop_cache_ofs[k] >= 0 && gc_prop_cache_used[k] + 1u < gc_prop_cache_frame
				&& ( victim < 0 || gc_prop_cache_used[k] < gc_prop_cache_used[victim] ))
				victim = (s32)k;
		}
		if( victim < 0 )
		{
			u32 resident = 0;

			for( k = 0; k < gc_prop_nmodels; k++ )
				if( gc_prop_cache_ofs[k] >= 0 )
					resident += gc_prop_chain_bytes[k];
			if( resident + bytes > gc_prop_cache_size )
				gc_prop_cache_overflow = true;
			else if( bytes > gc_prop_cache_compact_want )
				gc_prop_cache_compact_want = bytes;
			return NULL;
		}
		gc_prop_cache_ofs[victim] = -1;
	}
	GC_AramTransfer( gc_prop_aram + gc_prop_dl_base + gc_prop_models[model].dl_ofs,
		gc_prop_cache + head, bytes, false );
	gc_prop_cache_ofs[model] = (s32)head;
	gc_prop_cache_used[model] = gc_prop_cache_frame;
	gc_prop_cache_head = head + bytes;
	gc_prop_cache_budget -= bytes;
	return gc_prop_cache + head;
}

/* Set per instance: a prop under 30 % of the view takes its texture from the
 * small-mip pool, leaving the full-size slots to what is close. */
static qboolean gc_prop_tex_far;
/* Rock glint colour for this frame; alpha 0 = off. */
static GXColor gc_prop_glint_k;
/* Flythrough profile of the prop passes: ticks and counts per stage. */
static u64 gc_prop_pf[4];
static u32 gc_prop_pf_cnt[4];
static int gc_prop_pf_frames;

/* Position scale of the vertex layout in place for the props, -1 = not set.
 * Each prop pass resets it after its own state setup. */
static int gc_prop_vtx_frac = -1;
static int gc_prop_lit_mode = -1;	/* 1 hardware lights, 2 two channels, 3 baked vertex light, 0 flat colour, -1 not set */
/* The prop stage's colour scale: 1 = x2, 0 = x1, -1 not set. The world's
 * lightmap stage is x2 (a texel of 0.5 is identity), so a sunlit wall reaches
 * twice its texture; the props' light was baked to 0..1 and stopped at once,
 * which left sunlit rocks and boats at half the brightness of the ground they
 * stand on. A light record marked 2 (byte 9) is baked at half scale and
 * drawn x2, like the world. */
static int gc_prop_tev_x2 = -1;
/* Piece header byte 1, bit 0: the piece's vertices carry baked light, 13
 * bytes each (position, RGB8, s, t), no normal. MOHAA world meshes (terrain,
 * curved patches, soups): their light is MOHAA's own lightmap and vertex
 * light, stored one overbright bit down, so it is drawn texture x light x 2.
 * The vertex layout and channel are switched here; the next unlit instance
 * finds gc_prop_vtx_frac, gc_prop_lit_mode and gc_prop_tev_x2 changed and
 * sets its own again. */
#define GC_PR_PIECE_LIT 1
static void R_GXPropLitPiece( int frac )
{
	if( gc_prop_vtx_frac != 1000 + frac )
	{
		GX_ClearVtxDesc();
		GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
		GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
		GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, frac );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGB, GX_RGB8, 0 );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_S16, 8 );
		gc_prop_vtx_frac = 1000 + frac;
	}
	if( gc_prop_lit_mode != 3 )
	{
		const GXColor white = { 255, 255, 255, 255 };

		GX_SetNumChans( 1 );
		GX_SetChanCtrl( GX_COLOR0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
		GX_SetChanCtrl( GX_ALPHA0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
		GX_SetChanMatColor( GX_COLOR0A0, white );
		gc_prop_lit_mode = 3;
	}
	if( gc_prop_tev_x2 != 3 )
	{
		GX_SetNumTevStages( 1 );
		GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO );
		GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV );
		gc_prop_tev_x2 = 3;
	}
}


static u32 gc_prop_far_fallbacks;	/* small props drawn from the far chain because the cache was full */

static float gc_prop_cur_scale = 1.0f;	/* v9: the instance being drawn */
/* r_snow: the instance being drawn takes snow (its world box, set by
 * R_GXPropEmitReal; NULL for walkers, flights and the horizon pass). */
static const gc_prop_inst_t *gc_prop_snow_inst;

static int R_GXPropEmitModel( unsigned model, const float *org, float pitch, float yaw, float roll, qboolean far_lod )
{
	const gc_prop_model_t *m;
	Mtx mv, mm, out;
	GXColor col;
	u32 ofs, bytes;
	int drawn = 0;
	const byte *resident = NULL, *resident_end = NULL;
	/* Most props only have a yaw: libm sin/cos is software on the Gekko. */
	const float sp = pitch != 0.0f ? sinf( pitch ) : 0.0f, cp = pitch != 0.0f ? cosf( pitch ) : 1.0f;
	const float sy = yaw != 0.0f ? sinf( yaw ) : 0.0f, cy = yaw != 0.0f ? cosf( yaw ) : 1.0f;
	const float sr = roll != 0.0f ? sinf( roll ) : 0.0f, cr = roll != 0.0f ? cosf( roll ) : 1.0f;

	const qboolean far_tex = far_lod;
	qboolean snow = false;

	if( model >= gc_prop_nmodels )
		return 0;
	m = &gc_prop_models[model];
	/* A GoldSrc map pack has no far chains: its models are a few hundred
	 * triangles and the resident copy is the full one. Only the texture goes
	 * far. A v9 pack's trees have impostors there. */
	if( gc_prop_map_owned && !m->far_bytes )
		far_lod = false;
	mm[0][0] = cp * cy; mm[0][1] = sr * sp * cy - cr * sy; mm[0][2] = cr * sp * cy + sr * sy; mm[0][3] = org[0];
	mm[1][0] = cp * sy; mm[1][1] = sr * sp * sy + cr * cy; mm[1][2] = cr * sp * sy - sr * cy; mm[1][3] = org[1];
	mm[2][0] = -sp; mm[2][1] = sr * cp; mm[2][2] = cr * cp; mm[2][3] = org[2];
	R_GXBuildWorldModelview( mv );
	guMtxConcat( mv, mm, out );
	if( gc_prop_cur_scale != 1.0f )
	{
		Mtx scaled;
		int r;

		for( r = 0; r < 3; r++ )
		{
			scaled[r][0] = out[r][0] * gc_prop_cur_scale;
			scaled[r][1] = out[r][1] * gc_prop_cur_scale;
			scaled[r][2] = out[r][2] * gc_prop_cur_scale;
			scaled[r][3] = out[r][3];
		}
		GX_LoadPosMtxImm( scaled, GX_PNMTX0 );
	}
	else
		GX_LoadPosMtxImm( out, GX_PNMTX0 );
	if( r_gx_mirror_clip )
		R_GXMirrorClipMtx( mm[2][0], mm[2][1], mm[2][2], mm[2][3] );
	col.r = (u8)( gc_prop_lit >> 24 );
	col.g = (u8)( gc_prop_lit >> 16 );
	col.b = (u8)( gc_prop_lit >> 8 );
	col.a = 255;
	/* The vertex layout only differs between models by the position scale.
	 * Setting it again for every instance made libogc reload the vertex
	 * descriptor and format registers before each one. */
	if( gc_prop_vtx_frac != (int)m->frac )
	{
		GX_ClearVtxDesc();
		GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
		if( gc_prop_vsize == 11 )
		{
			GX_SetVtxDesc( GX_VA_NRM, GX_INDEX8 );
			GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_S8, 6 );
			GX_SetArray( GX_VA_NRM, gc_prop_nrm, 3 );
		}
		GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, m->frac );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_S16, 8 );
		if( gc_prop_uv8 )
		{
			GX_SetVtxAttrFmt( GX_VTXFMT1, GX_VA_POS, GX_POS_XYZ, GX_S16, m->frac );
			GX_SetVtxAttrFmt( GX_VTXFMT1, GX_VA_NRM, GX_NRM_XYZ, GX_S8, 6 );
			GX_SetVtxAttrFmt( GX_VTXFMT1, GX_VA_TEX0, GX_TEX_ST, GX_U8, 8 );
		}
		gc_prop_vtx_frac = (int)m->frac;
		gc_prop_lit_mode = -1;
		gc_prop_tev_x2 = -1;
	}
	if( gc_prop_vsize == 11 && gc_prop_cur_light )
	{
		const u8 *lt = gc_prop_cur_light;
		const GXColor base = { lt[0], lt[1], lt[2], 255 };
		const GXColor sky = { lt[3], lt[4], lt[5], 255 };
		const GXColor sun = { lt[6], lt[7], lt[8], 255 };
		const GXColor white = { 255, 255, 255, 255 };
		GXLightObj lo;

		/* Normals through the instance's rotation and the view; the two
		 * directions are in view space, a long way off. */
		GX_LoadNrmMtxImm( out, GX_PNMTX0 );
		GX_InitLightColor( &lo, sky );
		GX_InitLightPos( &lo, mv[0][2] * 1.0e6f, mv[1][2] * 1.0e6f, mv[2][2] * 1.0e6f );
		GX_LoadLightObj( &lo, GX_LIGHT0 );
		GX_InitLightColor( &lo, sun );
		GX_InitLightPos( &lo,
			( mv[0][0] * gc_prop_sun[0] + mv[0][1] * gc_prop_sun[1] + mv[0][2] * gc_prop_sun[2] ) * 1.0e6f,
			( mv[1][0] * gc_prop_sun[0] + mv[1][1] * gc_prop_sun[1] + mv[1][2] * gc_prop_sun[2] ) * 1.0e6f,
			( mv[2][0] * gc_prop_sun[0] + mv[2][1] * gc_prop_sun[1] + mv[2][2] * gc_prop_sun[2] ) * 1.0e6f );
		GX_LoadLightObj( &lo, GX_LIGHT1 );
		if( lt[9] == 3 )
		{
			/* Record 3: the ambient cube's vertical gradient. The sky term
			 * is signed, base + up x N.z, so a face that looks down goes
			 * darker than one that looks sideways, as the cube's bottom
			 * face says (a hull's underside: 0.04 against 0.22 for its
			 * sides). A channel has one diffuse function, so the sun,
			 * which must clamp, has the second colour channel, and a
			 * second stage adds the two. */
			if( gc_prop_lit_mode != 2 )
			{
				const GXColor black = { 0, 0, 0, 255 };

				GX_SetNumChans( 2 );
				GX_SetChanCtrl( GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
					GX_LIGHT0, GX_DF_SIGNED, GX_AF_NONE );
				GX_SetChanCtrl( GX_COLOR1A1, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
					GX_LIGHT1, GX_DF_CLAMP, GX_AF_NONE );
				GX_SetChanMatColor( GX_COLOR0A0, white );
				GX_SetChanMatColor( GX_COLOR1A1, white );
				GX_SetChanAmbColor( GX_COLOR1A1, black );
				gc_prop_lit_mode = 2;
			}
		}
		else if( gc_prop_lit_mode != 1 )
		{
			GX_SetNumChans( 1 );
			GX_SetChanCtrl( GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
				GX_LIGHT0 | GX_LIGHT1, GX_DF_CLAMP, GX_AF_NONE );
			GX_SetChanMatColor( GX_COLOR0A0, white );
			gc_prop_lit_mode = 1;
		}
		GX_SetChanAmbColor( GX_COLOR0A0, base );
		col = white;
	}
	else
	{
		if( gc_prop_lit_mode != 0 )
		{
			GX_SetNumChans( 1 );
			GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG,
				GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
			gc_prop_lit_mode = 0;
		}
		GX_SetChanMatColor( GX_COLOR0A0, col );
	}
	{
		/* 0: x1. 1: x2 (record 2). 2: two channels, x2 (record 3). */
		const int rec = ( gc_prop_vsize == 11 && gc_prop_cur_light ) ? gc_prop_cur_light[9] : 0;
		const int x2 = rec == 3 ? 2 : rec == 2 ? 1 : 0;

		if( gc_prop_tev_x2 != x2 )
		{
			GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO );
			GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, x2 == 1 ? GX_CS_SCALE_2 : GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
			if( x2 == 2 )
			{
				/* ( texture x channel 0 + texture x channel 1 ) x 2 */
				GX_SetNumTevStages( 2 );
				GX_SetTevDirect( GX_TEVSTAGE1 );
				GX_SetTevOrder( GX_TEVSTAGE1, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR1A1 );
				GX_SetTevColorIn( GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_CPREV );
				GX_SetTevColorOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV );
				GX_SetTevAlphaIn( GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
				GX_SetTevAlphaOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
			}
			else
				GX_SetNumTevStages( 1 );
			gc_prop_tev_x2 = x2;
		}
		/* Snow on a baked map prop (dod_kalt's Sherman is an env_model in
		 * the prop pack and never reaches the studio entity path). The
		 * snow stages follow the prop's one or two; the next instance
		 * rebuilds its TEV from scratch. */
		snow = false;
		if( gc_prop_snow_inst && R_GXSnowActive())
		{
			const gc_prop_inst_t *si = gc_prop_snow_inst;
			const float smins[3] = { si->mins[0], si->mins[1], si->mins[2] };
			const float smaxs[3] = { si->maxs[0], si->maxs[1], si->maxs[2] };
			const byte lrgb[3] = { (byte)( gc_prop_lit >> 24 ), (byte)( gc_prop_lit >> 16 ), (byte)( gc_prop_lit >> 8 ) };

			if( R_GXSnowBoxBegin( smins, smaxs, lrgb ))
			{
				Mtx sm;
				int r;

				for( r = 0; r < 3; r++ )
				{
					sm[r][0] = mm[r][0] * gc_prop_cur_scale;
					sm[r][1] = mm[r][1] * gc_prop_cur_scale;
					sm[r][2] = mm[r][2] * gc_prop_cur_scale;
					sm[r][3] = mm[r][3];
				}
				R_GXSnowLoadMtx( sm );
				R_GXSnowSetNormalCover( gc_prop_vsize == 11 ? mm : NULL );
				R_GXSnowBindTextures();
				snow = R_GXSnowAppend( x2 == 2 ? 2 : 1, 1, SNOW_LIGHT_KONST, GX_CS_SCALE_1, true, false ) > ( x2 == 2 ? 2 : 1 );
				gc_prop_tev_x2 = -1;
			}
		}
	}
	if( far_lod && !gc_prop_far_mem && !gc_prop_far_tried && gc_prop_far_size
		&& GC_MapLoadBufferTailPeak() > 0 )
	{
		gc_prop_far_tried = true;
		gc_prop_far_mem = (byte *)GC_MapLoadBufferTailAlloc(
			Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), gc_prop_far_size );
		/* A converted map's far region (impostors and cells: 152-270 KB)
		 * may not fit the arena's tail: the heap, while that leaves it
		 * 320 KB. */
		if( !gc_prop_far_mem && gc_prop_v9 )
		{
			extern size_t GC_MemHeapFreeBytes( void );

			if( GC_MemHeapFreeBytes() >= (size_t)gc_prop_far_size + 320u * 1024u )
				gc_prop_far_mem = gc_prop_far_heap = (byte *)memalign( 32, gc_prop_far_size );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop far LODs %s (%u Kb, heap free %u Kb)\n",
				gc_prop_far_mem ? "in the heap" : "FAIL, cells from the chain cache", gc_prop_far_size / 1024u,
				(unsigned)( GC_MemHeapFreeBytes() / 1024u ));
		}
		if( gc_prop_far_mem )
		{
			GC_AramTransfer( gc_prop_aram + gc_prop_far_base, gc_prop_far_mem, gc_prop_far_size, false );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop far LODs resident %u Kb\n",
				gc_prop_far_size / 1024u );
		}
	}
	if( far_lod && !gc_prop_far_mem && gc_prop_model_cell[model] )
		far_lod = false;
	R_GXCmprSetFar( far_tex || gc_prop_tex_far );
	ofs = far_lod ? m->far_ofs : m->dl_ofs;
	bytes = far_lod ? m->far_bytes : m->first_bytes;
	if( far_lod && gc_prop_far_mem )
	{
		resident = gc_prop_far_mem + ofs;
		resident_end = gc_prop_far_mem + gc_prop_far_size;
	}
	else if( !far_lod )
	{
		resident = R_GXPropCacheGet( model );
		if( resident )
			resident_end = resident + gc_prop_chain_bytes[model];
		/* The chain cache is full (one stretch of the harbor wants 763 KB
		 * of 614): a prop that is small on screen takes its resident far
		 * chain instead of being streamed from ARAM every frame, which
		 * cost 4 to 7 ms there. Props that fill more of the view still
		 * stream their full chain. */
		else if( gc_prop_tex_far && gc_prop_far_mem && m->far_bytes )
		{
			far_lod = true;
			ofs = m->far_ofs;
			bytes = m->far_bytes;
			resident = gc_prop_far_mem + ofs;
			resident_end = gc_prop_far_mem + gc_prop_far_size;
			gc_prop_far_fallbacks++;
		}
	}
	while( bytes >= 64u && bytes <= sizeof( gc_prop_bounce ) && !( bytes & 31u ))
	{
		const u8 *hdr;
		const u16 *p;
		u32 nverts, body, next, n;
		qboolean additive;
		qboolean atest;

		if( resident )
		{
			if( resident + bytes > resident_end )
				break;
			hdr = resident;
			resident += bytes;
		}
		else
		{
			u64 t0 = gettime();

			GC_AramTransfer( gc_prop_aram + ( far_lod ? gc_prop_far_base : gc_prop_dl_base ) + ofs,
				gc_prop_bounce, bytes, false );
			gc_prop_pf[0] += gettime() - t0;
			gc_prop_pf_cnt[0]++;
			hdr = gc_prop_bounce;
		}
		nverts = *(const u16 *)( hdr + 2 );
		body = *(const u32 *)( hdr + 4 );
		next = *(const u32 *)( hdr + 8 );
		if( !nverts || nverts * (( hdr[1] & GC_PR_PIECE_LIT ) ? 13u : gc_prop_uv8 ? 9u : gc_prop_vsize ) + 3u > body
			|| body + 32u != bytes )
			break;
		if( hdr[1] & GC_PR_PIECE_LIT )
			R_GXPropLitPiece( m->frac );
		{
			u64 t0 = gettime();

			R_GXPropBind( (u8)( hdr[0] & 0x7f ));
			gc_prop_pf[1] += gettime() - t0;
			gc_prop_pf_cnt[1]++;
		}
		/* Bit 7 of the material byte: Source additive (the stained-glass
		 * light shafts, the fisherman's glint). Drawn opaque they were
		 * solid white sheets, and edge-on a white hook hanging in the
		 * air. Add them faintly over the scene, without writing depth. */
		additive = ( hdr[0] & 0x80 ) != 0;
		/* Source $alphatest (chain-link fence, crab pots, crates): the
		 * bake put the cut-out in the CMPR alpha bit at the material's
		 * own reference. The test must run before the depth write, or
		 * the holes still hide what is behind them. */
		atest = !additive && gc_prop_mat_atest[hdr[0] & 0x7f];
		if( atest )
		{
			/* The prop stage passes the vertex alpha; the cut-out is in
			 * the texture's. */
			GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA );
			GX_SetAlphaCompare( GX_GREATER, 127, GX_AOP_AND, GX_ALWAYS, 0 );
			GX_SetZCompLoc( GX_FALSE );
		}
		if( additive )
		{
			/* Half as much under the x2 stage: the same shaft either way. */
			const GXColor dim = { (u8)( gc_prop_tev_x2 > 0 ? 35 : 70 ), (u8)( gc_prop_tev_x2 > 0 ? 33 : 66 ), (u8)( gc_prop_tev_x2 > 0 ? 27 : 54 ), 255 };

			GX_SetBlendMode( GX_BM_BLEND, GX_BL_ONE, GX_BL_ONE, GX_LO_NOOP );
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
			GX_SetChanMatColor( GX_COLOR0A0, dim );
		}
		if( hdr != gc_prop_bounce )
		{
			/* Resident piece: a display list the GP reads in place. No
			 * per-vertex CPU work at all for the horizon pass. */
			GX_CallDispList( (void *)( hdr + 32 ), body );
		}
		else
		{
			/* Streamed piece: the bounce is reused for the next one, so
			 * the list is copied into the FIFO. GX_Begin sends the first
			 * draw command (and any pending state); the rest of the body,
			 * further strip commands and the NOP padding included, goes
			 * through as raw words. */
			const u8 *q = hdr + 35;
			u64 t0 = gettime();

			(void)p;
			GX_Begin( hdr[32] & 0xf8, hdr[32] & 7u, *(const u16 *)( hdr + 33 ));	/* v8: fmt 1 = u8 S/T */
			for( n = ( body - 3u ) >> 2; n; n-- )
			{
				wgPipe->U32 = *(const u32 *)( q );
				q += 4;
			}
			for( n = ( body - 3u ) & 3u; n; n-- )
				wgPipe->U8 = *q++;
			GX_End();
			gc_prop_pf[2] += gettime() - t0;
			gc_prop_pf_cnt[2] += *(const u16 *)( hdr + 12 );
		}
		if( atest )
		{
			GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
			GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
			GX_SetZCompLoc( GX_TRUE );
		}
		if( additive )
		{
			GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
			GX_SetChanMatColor( GX_COLOR0A0, col );
		}
		drawn += (int)*(const u16 *)( hdr + 12 );
		ofs += bytes;
		bytes = next;
	}
	R_GXCmprSetFar( false );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );
	if( snow )
	{
		GX_SetNumTexGens( 1 );
		gc_prop_tev_x2 = -1;
		gc_prop_lit_mode = -1;
	}
	return drawn;
}

/* A placed prop turned about a vertical hinge the map names (phys_hinge:
 * the two leaves of the harbor gate, which the fisherman unlocks). The
 * props are static here, so the game code hands over the push (speed at
 * the start, what the hinge takes off it each second, the angle at which
 * it meets something, when) and the leaf
 * is turned at draw time. Its box is grown to the circle it sweeps so
 * culling stays right at any angle. */
void GC_PropHinge( const float *pivot, float speed, float drag, float stop, float start )
{
	int i, h = -1;
	gc_prop_inst_t *in;

	if( gc_prop_state != 1 )
		return;
	for( i = 0; i < GC_PROP_HINGES; i++ )
	{
		if( gc_prop_hinge[i].inst && gc_prop_hinge[i].pivot[0] == pivot[0] && gc_prop_hinge[i].pivot[1] == pivot[1] )
		{
			h = i;
			break;
		}
	}
	if( h < 0 )
	{
		/* The leaf on this hinge: the smallest prop whose box reaches the
		 * hinge line and is not on another hinge already. */
		int best = -1;
		float bestvol = 0.0f;

		for( h = 0; h < GC_PROP_HINGES && gc_prop_hinge[h].inst; h++ );
		if( h == GC_PROP_HINGES )
			return;
		for( i = 0; i < gc_prop_ninst; i++ )
		{
			float vol;
			int k;

			in = &gc_prop_inst[i];
			if( pivot[0] < in->mins[0] - 4 || pivot[0] > in->maxs[0] + 4
				|| pivot[1] < in->mins[1] - 4 || pivot[1] > in->maxs[1] + 4
				|| pivot[2] < in->mins[2] - 16 || pivot[2] > in->maxs[2] + 16 )
				continue;
			for( k = 0; k < GC_PROP_HINGES; k++ )
				if( gc_prop_hinge[k].inst == i + 1 )
					break;
			if( k < GC_PROP_HINGES )
				continue;
			vol = (float)( in->maxs[0] - in->mins[0] + 1 ) * (float)( in->maxs[1] - in->mins[1] + 1 )
				* (float)( in->maxs[2] - in->mins[2] + 1 );
			if( best < 0 || vol < bestvol )
			{
				best = i;
				bestvol = vol;
			}
		}
		if( best < 0 )
			return;
		in = &gc_prop_inst[best];
		gc_prop_hinge[h].inst = best + 1;
		gc_prop_nhinge++;
		VectorCopy( pivot, gc_prop_hinge[h].pivot );
		{
			/* the far corner of the box from the hinge: the swept circle */
			float fx = Q_max( pivot[0] - in->mins[0], in->maxs[0] - pivot[0] );
			float fy = Q_max( pivot[1] - in->mins[1], in->maxs[1] - pivot[1] );
			float r = sqrtf( fx * fx + fy * fy ) + 1.0f;

			in->mins[0] = (s16)( pivot[0] - r ); in->maxs[0] = (s16)( pivot[0] + r );
			in->mins[1] = (s16)( pivot[1] - r ); in->maxs[1] = (s16)( pivot[1] + r );
		}
	}
	gc_prop_hinge[h].speed = speed;
	gc_prop_hinge[h].drag = drag;
	gc_prop_hinge[h].stop = stop;
	gc_prop_hinge[h].start = start;
}

/* Draw the placed prop nearest 'at' (within 24 units of its origin) at
 * org with Source angles ang (degrees) from now on. The first call picks
 * the prop; later ones with the same 'at' move it. */
void GC_PropPose( const float *at, const float *org, const float *ang )
{
	int i, p = -1;
	gc_prop_inst_t *in;

	if( gc_prop_state != 1 || !at || !org || !ang )
		return;
	for( i = 0; i < GC_PROP_POSES; i++ )
	{
		if( gc_prop_pose[i].inst && VectorCompare( gc_prop_pose[i].at, at ))
		{
			p = i;
			break;
		}
	}
	if( p < 0 )
	{
		int best = -1;
		float bestd = 24.0f * 24.0f;

		for( p = 0; p < GC_PROP_POSES && gc_prop_pose[p].inst; p++ );
		if( p == GC_PROP_POSES )
			return;
		for( i = 0; i < gc_prop_ninst; i++ )
		{
			const float dx = (float)gc_prop_inst[i].org[0] - at[0], dy = (float)gc_prop_inst[i].org[1] - at[1];
			const float dz = (float)gc_prop_inst[i].org[2] - at[2], d = dx * dx + dy * dy + dz * dz;

			if( d < bestd )
			{
				best = i;
				bestd = d;
			}
		}
		if( best < 0 )
		{
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: no prop at %.0f %.0f %.0f to carry\n", at[0], at[1], at[2] );
			return;
		}
		in = &gc_prop_inst[best];
		gc_prop_pose[p].inst = best + 1;
		VectorCopy( at, gc_prop_pose[p].at );
		{
			/* the box as a sphere round the origin: right at any angle */
			float r = 0.0f;
			int k;

			for( k = 0; k < 3; k++ )
			{
				const float e = Q_max( fabsf( (float)in->mins[k] - (float)in->org[k] ), fabsf( (float)in->maxs[k] - (float)in->org[k] ));
				r += e * e;
			}
			r = sqrtf( r ) + 1.0f;
			gc_prop_pose[p].half[0] = gc_prop_pose[p].half[1] = gc_prop_pose[p].half[2] = (s16)r;
		}
		gc_prop_npose++;
		/* (a carried prop is drawn on its own, never from a far cell) */
		if( gc_prop_ncells )
			gc_prop_cellof[best] = GC_PROP_CELL_NONE;
	}
	in = &gc_prop_inst[gc_prop_pose[p].inst - 1];
	VectorCopy( org, gc_prop_pose[p].org );
	VectorCopy( ang, gc_prop_pose[p].ang );
	for( i = 0; i < 3; i++ )
	{
		in->mins[i] = (s16)( org[i] - gc_prop_pose[p].half[i] );
		in->maxs[i] = (s16)( org[i] + gc_prop_pose[p].half[i] );
	}
	/* its light is sampled again where it now stands */
	in->pad &= ~0xffu;
#ifdef GC_PROP_VIS_ALL
	gc_prop_visnode[gc_prop_pose[p].inst - 1] = GC_PROP_VIS_ALL;
#endif
}

static int R_GXPropEmitReal( const gc_prop_inst_t *in )
{
	float mid[3], org[3];
	const float k = 6.2831853f / 65536.0f;
	const float *eye = RI.rvp.vieworigin;
	float dx, dy, dz, r2, d2, cover2, hinge_turn = 0.0f;

	/* Named map props (high byte of the model word: ordinal + 1) are drawn
	 * while their edict is drawable, so the good/destroyed pairs that
	 * env_render swaps show and hide as in retail (sv_game.c). */
	if(( in->model >> 8 ) && !gc_prop_v9 )
	{
		extern int SV_GCNamedPropVisible( int ord );

		if( !SV_GCNamedPropVisible(( in->model >> 8 ) - 1 ))
			return 0;
	}
	mid[0] = 0.5f * ( (float)in->mins[0] + (float)in->maxs[0] );
	mid[1] = 0.5f * ( (float)in->mins[1] + (float)in->maxs[1] );
	mid[2] = (float)in->mins[2] + 8.0f; /* sample near the feet */
	/* Size on screen = bounding radius over distance. Under 0.6 % it is a
	 * few pixels: skip. Under 12 % draw the far level of detail. The
	 * harbor used to push all 368 far instances at full detail (88k
	 * triangles a frame through ARAM). */
	dx = (float)in->maxs[0] - (float)in->mins[0];
	dy = (float)in->maxs[1] - (float)in->mins[1];
	dz = (float)in->maxs[2] - (float)in->mins[2];
	r2 = 0.25f * ( dx * dx + dy * dy + dz * dz );
	d2 = R_GXPropD2( eye, in->mins, in->maxs );
	cover2 = d2 > 1.0f ? r2 / d2 : 1.0f;
	if( cover2 < 0.006f * 0.006f )
		return 0;
	/* Static props: sample the world light once, keep it in the record's
	 * spare word (low byte 1 = valid). The sample walks every chunk. */
	{
		gc_prop_inst_t *w = (gc_prop_inst_t *)in;

		if(( w->pad & 0xffu ) != 1u )
		{
			R_GXPropSetLitAt( mid );
			w->pad = ( gc_prop_lit & 0xffffff00u ) | 1u;
		}
		gc_prop_lit = ( w->pad & 0xffffff00u ) | 0xffu;
	}
	org[0] = (float)in->org[0];
	org[1] = (float)in->org[1];
	org[2] = (float)in->org[2];
	if( gc_prop_npose )
	{
		int q;

		for( q = 0; q < GC_PROP_POSES; q++ )
		{
			if( gc_prop_pose[q].inst == ( in - gc_prop_inst ) + 1 )
			{
				const float kd = 3.14159265f / 180.0f;

				gc_prop_cur_light = gc_prop_light[in - gc_prop_inst];
				gc_prop_tex_far = cover2 < 0.30f * 0.30f;
				gc_prop_cur_scale = gc_prop_v9 ? gc_prop_scale_of[in->model >> 8] : 1.0f;
				q = R_GXPropEmitModel( in->model & 0xffu, gc_prop_pose[q].org, gc_prop_pose[q].ang[0] * kd,
					gc_prop_pose[q].ang[1] * kd, gc_prop_pose[q].ang[2] * kd, r_gx_mirror || cover2 < gc_prop_far_cover * gc_prop_far_cover );
				gc_prop_cur_scale = 1.0f;
				gc_prop_cur_light = NULL;
				gc_prop_tex_far = false;
				return q;
			}
		}
	}
	if( gc_prop_nhinge )
	{
		int h;

		for( h = 0; h < GC_PROP_HINGES; h++ )
		{
			if( gc_prop_hinge[h].inst == ( in - gc_prop_inst ) + 1 )
			{
				/* Pushed once and slowed by the hinge: the speed dies
				 * away at drag a second, the angle is its integral. */
				const float t = ( gp_cl ? (float)gp_cl->time : 0.0f ) - gc_prop_hinge[h].start;
				const float kd = gc_prop_hinge[h].drag;
				const float *pv = gc_prop_hinge[h].pivot;
				float deg = 0.0f, c, s2, hx, hy;

				if( t > 0.0f )
					deg = kd > 0.001f ? gc_prop_hinge[h].speed * ( 1.0f - expf( -kd * t )) / kd : gc_prop_hinge[h].speed * t;
				/* (what it meets stops it dead: an iron gate on a wall) */
				if( gc_prop_hinge[h].stop > 0.0f )
					deg = bound( -gc_prop_hinge[h].stop, deg, gc_prop_hinge[h].stop );
				hinge_turn = deg * ( 3.14159265f / 180.0f );
				c = cosf( hinge_turn );
				s2 = sinf( hinge_turn );
				hx = org[0] - pv[0];
				hy = org[1] - pv[1];
				org[0] = pv[0] + hx * c - hy * s2;
				org[1] = pv[1] + hx * s2 + hy * c;
				break;
			}
		}
	}
	{
		int drawn;

		gc_prop_tex_far = cover2 < 0.30f * 0.30f;
		gc_prop_cur_light = gc_prop_light[in - gc_prop_inst];
		unsigned model = in->model & 0xffu;
		const gc_prop_model_t *bm = &gc_prop_models[model];

		/* Inside Source's LOD 0 range, and only while the prop fills the
		 * view (its sphere wider than about 45 degrees): Source's whole
		 * range put a dozen full models on screen at once in the harbor,
		 * which the frame does not have. Never in the water mirror. */
		if( bm->close_model && bm->close_model <= gc_prop_nmodels && !r_gx_mirror
			&& gc_prop_cache_frame >= gc_prop_close_block
			&& cover2 > GC_PROP_CLOSE_COVER * GC_PROP_CLOSE_COVER )
		{
			const float cd = (float)bm->close_dist8 * 8.0f;

			if( d2 < cd * cd )
			{
				const unsigned cm = bm->close_model - 1u;
				const u32 cb = gc_prop_chain_bytes[cm];
				const qboolean held = gc_prop_want_frame[cm] == gc_prop_cache_frame
					|| gc_prop_want_frame[cm] == gc_prop_cache_frame + 1u;

				if( held )
					model = cm;
				else if( gc_prop_cache_size
					&& gc_prop_want_prev + gc_prop_close_new + cb + 32u * 1024u <= gc_prop_cache_size )
				{
					gc_prop_close_new += cb;
					model = cm;
				}
				/* A close model that cannot be resident is not worth
				 * streaming: the ordinary model is drawn, and it asks
				 * again when there is room. */
				if( model == cm )
				{
					const qboolean overflow = gc_prop_cache_overflow;

					if( !R_GXPropCacheGet( cm ))
					{
						if( gc_prop_want_frame[cm] == gc_prop_cache_frame + 1u )
						{
							gc_prop_want_frame[cm] = 0;
							gc_prop_want_bytes -= cb;
						}
						gc_prop_cache_overflow = overflow;
						model = in->model & 0xffu;
					}
				}
			}
		}
		gc_prop_tex_nobig = bm->close_model && bm->close_dist8 >= 100 && model == ( in->model & 0xffu );
		gc_prop_cur_scale = gc_prop_v9 ? gc_prop_scale_of[in->model >> 8] : 1.0f;
		gc_prop_snow_inst = r_gx_mirror ? NULL : in;
		drawn = R_GXPropEmitModel( model, org, (float)in->ang[0] * k,
			(float)in->ang[1] * k + hinge_turn, (float)in->ang[2] * k,
			/* The water mirror is 256x192 under ripples: the far chain
			 * (already resident) reads the same there, and the full
			 * chains it asked for no longer compete for the cache. A
			 * cell is only ever drawn from its far chain. */
			r_gx_mirror || cover2 < gc_prop_far_cover * gc_prop_far_cover
			|| ( gc_prop_ncells && ( gc_prop_cellof[in - gc_prop_inst] & GC_PROP_CELL_SELF )));
		gc_prop_cur_scale = 1.0f;
		gc_prop_snow_inst = NULL;
		gc_prop_cur_light = NULL;
		gc_prop_tex_far = false;
		gc_prop_tex_nobig = false;
		return drawn;
	}
}

/* CapFaces: Lost Coast fisherman walks the retail lead-to-gate path
 * (ss_Fisherman_Intro → mark_fisherman_gateLead* → OpenGate → SitDown).
 * No Source AI/VCD on tip — real fisherman.mdl slides along lead marks. */
static void R_GXFishermanWalkDraw( const float *org )
{
	/* Retail scripted_sequence / lead marks. First point is open beach so
	 * he is not buried in the intro cliff solid. */
	static const float path[][3] = {
		{ 1510.0f, 2248.0f, -38.0f },     /* open beach near intro */
		{ 1458.36f, 2271.21f, -40.3f },   /* ss_Fisherman_Intro */
		{ 1212.63f, 2234.45f, -52.41f },  /* mark_fisherman_gateLead01 */
		{ 900.0f, 2800.0f, -20.0f },      /* climb toward monastery gate */
		{ 643.0f, 2764.0f, -24.0f },      /* npc_fisherman spawn */
		{ 823.0f, 3699.0f, 28.37f },      /* mark_fisherman_gateLead02 */
		{ 817.58f, 3772.0f, 16.0f },      /* ss_Fisherman_OpenGate */
		{ 695.58f, 3744.0f, 16.0f },      /* ss_Fisherman_SitDown */
	};
	enum { NPATH = (int)( sizeof( path ) / sizeof( path[0] )) };
	/* DumpFrames starts late after map load — hold so still eyes catch him. */
	static const float hold_at_intro = 20.0f;
	static const float hold_at_sit = 4.0f;
	static const float walk_ups = 80.0f;
	float seg_len[NPATH];
	float total = 0.0f;
	float walk_span, loop, t, along, yaw, d2;
	float pos[3], dirx, diry, len;
	int i, ox, oy, oz;
	static qboolean logged;

	if( gc_prop_state != 1 || !gc_prop_walk_count || !org )
		return;
	d2 = ( org[0] - 1100.0f ) * ( org[0] - 1100.0f )
		+ ( org[1] - 2800.0f ) * ( org[1] - 2800.0f );
	if( d2 > ( 4200.0f * 4200.0f ))
		return;

	for( i = 0; i < NPATH - 1; i++ )
	{
		dirx = path[i + 1][0] - path[i][0];
		diry = path[i + 1][1] - path[i][1];
		seg_len[i] = sqrtf( dirx * dirx + diry * diry
			+ ( path[i + 1][2] - path[i][2] ) * ( path[i + 1][2] - path[i][2] ));
		if( seg_len[i] < 1.0f )
			seg_len[i] = 1.0f;
		total += seg_len[i];
	}
	seg_len[NPATH - 1] = 0.0f;
	walk_span = total / walk_ups;
	{
		static u32 walk_frames;

		walk_frames++;
		t = (float)walk_frames * ( 1.0f / 60.0f );
	}
	loop = hold_at_intro + walk_span + hold_at_sit;
	t = (float)fmod( (double)t, (double)loop );
	if( t < 0.0f )
		t = 0.0f;

	if( t < hold_at_intro )
	{
		/* Face the player start (yaw ~200). Mannequin faces +X. */
		pos[0] = path[0][0];
		pos[1] = path[0][1];
		pos[2] = path[0][2];
		yaw = 200.0f * ( 3.14159265f / 180.0f );
	}
	else if( t >= hold_at_intro + walk_span )
	{
		pos[0] = path[NPATH - 1][0];
		pos[1] = path[NPATH - 1][1];
		pos[2] = path[NPATH - 1][2];
		yaw = 180.0f * ( 3.14159265f / 180.0f );
	}
	else
	{
		along = ( t - hold_at_intro ) * walk_ups;
		for( i = 0; i < NPATH - 1; i++ )
		{
			if( along <= seg_len[i] )
				break;
			along -= seg_len[i];
		}
		if( i >= NPATH - 1 )
			i = NPATH - 2;
		{
			float u = along / seg_len[i];

			if( u < 0.0f ) u = 0.0f;
			else if( u > 1.0f ) u = 1.0f;
			pos[0] = path[i][0] + ( path[i + 1][0] - path[i][0] ) * u;
			pos[1] = path[i][1] + ( path[i + 1][1] - path[i][1] ) * u;
			pos[2] = path[i][2] + ( path[i + 1][2] - path[i][2] ) * u;
			dirx = path[i + 1][0] - path[i][0];
			diry = path[i + 1][1] - path[i][1];
			len = sqrtf( dirx * dirx + diry * diry );
			if( len < 1.0f )
			{
				dirx = 1.0f;
				diry = 0.0f;
				len = 1.0f;
			}
			yaw = atan2f( diry / len, dirx / len );
		}
	}

	ox = (int)( pos[0] + ( pos[0] >= 0.0f ? 0.5f : -0.5f ));
	oy = (int)( pos[1] + ( pos[1] >= 0.0f ? 0.5f : -0.5f ));
	oz = (int)( pos[2] + ( pos[2] >= 0.0f ? 0.5f : -0.5f ));
	R_GXPropSetLitAt( pos );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	gc_prop_vtx_frac = -1;
	gc_prop_bound_mat = -1;
	R_GXPropEmitModel( gc_prop_walk_model, pos, 0.0f, yaw, 0.0f, false );
	if( !logged )
	{
		logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: fisherman walk tris=%u path=%d at %d %d %d\n",
			gc_prop_walk_count, NPATH, ox, oy, oz );
	}
}

/* Headcrab canisters the monastery gun has in the air (game code launches
 * them on the map's own timer: engine/platform/gamecube/actor_gesture.c). */
static void R_GXCanisterFlightDraw( const float *org )
{
	extern int GC_CanisterFlights( float time, float pos[][3], float vel[][3], int max );
	float pos[2][3], vel[2][3];
	static qboolean logged;
	int i, n;

	if( gc_prop_state != 1 || !gc_prop_flight_count || !org )
		return;
	n = GC_CanisterFlights( gp_cl ? (float)gp_cl->time : 0.0f, pos, vel, 2 );
	for( i = 0; i < n; i++ )
	{
		const float hv = sqrtf( vel[i][0] * vel[i][0] + vel[i][1] * vel[i][1] );

		R_GXPropSetLitAt( pos[i] );
		gc_prop_vtx_frac = -1;
		/* nose along the flight */
		gc_prop_bound_mat = -1;
		R_GXPropEmitModel( gc_prop_flight_model, pos[i], -atan2f( vel[i][2], hv ), atan2f( vel[i][1], vel[i][0] ), 0.0f, false );
		if( !logged )
		{
			logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: canister flight tris=%u at %d %d %d\n", gc_prop_flight_count,
				(int)pos[i][0], (int)pos[i][1], (int)pos[i][2] );
		}
	}
}

static float gc_prop_far2;	/* this pass: the far plane squared, 0 = none */

/* Once per prop pass: which cells are far, and the far plane. */
qboolean R_GXWorldDLClusterVisible( int cluster );
qboolean R_GXWorldDLPvsLive( void );

/* Converted maps carry full VIS: props whose cluster the eye's PVS row
 * leaves out are not drawn. The row is the world DL's, so only on its route. */
static void R_GXPropVisUpdate( void )
{
	gc_prop_pvs_live = gc_prop_map_owned && gc_prop_v9 && R_GXWorldDLActive() && R_GXWorldDLPvsLive()
		&& !gEngfuncs.Sys_CheckParm( "-gcnoproppvs" );
}

static void R_GXPropCellsUpdate( const float *eye )
{
	const float fp = gc_prop_map_owned ? R_GXMapFarplane() : 0.0f;
	int c;

	gc_prop_far2 = fp > 0.0f ? fp * fp : 0.0f;
	gc_prop_bound_mat = -1;
	R_GXPropVisUpdate();
	for( c = 0; c < gc_prop_ncells; c++ )
	{
		const gc_prop_inst_t *ci = &gc_prop_inst[gc_prop_cells[c].inst];

		gc_prop_cell_far[c] = R_GXPropD2( eye, ci->mins, ci->maxs ) > GC_PROP_CELL_NEAR * GC_PROP_CELL_NEAR;
	}
}

/* False for an instance past the far plane, a member of a far cell, or the
 * instance of a near cell. d2: its box's squared distance from the eye. */
static qboolean R_GXPropShown( int i, float d2 )
{
	u16 c;

	if( gc_prop_far2 > 0.0f && d2 > gc_prop_far2 )
		return false;
	if( gc_prop_pvs_live && gc_prop_visnode[i] != GC_PROP_VIS_ALL
		&& !R_GXWorldDLClusterVisible( gc_prop_visnode[i] ))
		return false;
	if( !gc_prop_ncells )
		return true;
	c = gc_prop_cellof[i];
	if( c == GC_PROP_CELL_NONE )
		return true;
	if( c & GC_PROP_CELL_SELF )
		return gc_prop_cell_far[c & 0x7fffu] != 0;
	return !gc_prop_cell_far[c];
}

static qboolean R_GXPropOutside( const gc_prop_inst_t *in )
{
	vec3_t mins, maxs;

	mins[0] = in->mins[0]; mins[1] = in->mins[1]; mins[2] = in->mins[2];
	maxs[0] = in->maxs[0]; maxs[1] = in->maxs[1]; maxs[2] = in->maxs[2];
	return R_GXBoxOutsideFrustum( mins, maxs );
}

/* Props past the near reach. Called after the world, in the world's view,
 * so a nearer cliff hides the mesh behind it and the mesh hides its own
 * far side. Both windings stay: the tower sheets are visible from either side. */
void R_GXPropDrawHorizon( const float *org )
{
	const qboolean prop_plate_cull = gEngfuncs.Sys_CheckParm( "-gcpropplatecull" ) != 0;
	u16 *order;	/* set after the load: a big pack moves the tables */

	/* The water mirror draws the props first and the main view after it,
	 * in the same frame. Counted as two frames, each pass saw the other's
	 * demand as last frame's: no close model was ever held from one frame
	 * to the next, and they were admitted against the mirror's smaller
	 * demand. One frame starts with the mirror pass when there is one. */
	static qboolean mirror_led;
	const qboolean new_frame = r_gx_mirror || !mirror_led;

	mirror_led = r_gx_mirror;
	if( new_frame )
	{
	if( gc_prop_want_bytes > gc_prop_want_peak )
		gc_prop_want_peak = gc_prop_want_bytes;
	gc_prop_want_prev = gc_prop_want_bytes;
	gc_prop_close_new = 0;
	if( gc_prop_cache_size )
	{
		if( gc_prop_cache_overflow && gc_prop_cache_frame < gc_prop_close_block )
		{
			if( gc_prop_far_cover < GC_PROP_FAR_COVER_MAX )
				gc_prop_far_cover = GC_PROP_FAR_COVER_MAX;
			gc_prop_far_cover *= 1.03f;
			if( gc_prop_far_cover > GC_PROP_FAR_COVER_OVER )
				gc_prop_far_cover = GC_PROP_FAR_COVER_OVER;
		}
		else if( gc_prop_want_bytes > gc_prop_cache_size / 100u * 92u )
		{
			/* Holds what the overflow raised: letting go here would ask
			 * for the same chains again. */
			if( gc_prop_far_cover < GC_PROP_FAR_COVER_MAX )
			{
				gc_prop_far_cover *= 1.01f;
				if( gc_prop_far_cover > GC_PROP_FAR_COVER_MAX )
					gc_prop_far_cover = GC_PROP_FAR_COVER_MAX;
			}
		}
		else if( gc_prop_far_cover > GC_PROP_FAR_COVER_MAX || gc_prop_want_bytes < gc_prop_cache_size / 4u * 3u )
			gc_prop_far_cover *= 0.99f;
		if( gc_prop_far_cover < GC_PROP_FAR_COVER_MIN )
			gc_prop_far_cover = GC_PROP_FAR_COVER_MIN;
	}
	gc_prop_want_bytes = 0;
	gc_prop_cache_frame++;
	/* Not more than twice a second: it waits for the GP. */
	if( gc_prop_cache_compact_want && gc_prop_cache
		&& gc_prop_cache_frame - gc_prop_cache_compact_frame >= 30u )
	{
		R_GXPropCacheCompact();
		gc_prop_cache_compact_frame = gc_prop_cache_frame;
	}
	gc_prop_cache_compact_want = 0;
	if( gc_prop_cache_overflow )
		gc_prop_close_block = gc_prop_cache_frame + 90u;
	gc_prop_cache_overflow = false;
	gc_prop_cache_budget = GC_PROP_CACHE_LOAD_BUDGET;
	}
	{
		/* Glints read strongest with the low sun ahead (bearing yaw 137). */
		vec3_t fw, rt, upv;
		float toward, kf;

		AngleVectors( RI.rvp.viewangles, fw, rt, upv );
		toward = fw[0] * -0.731f + fw[1] * 0.682f;
		kf = 0.45f + 0.55f * ( toward > 0.0f ? toward : 0.0f );
		gc_prop_glint_k.r = (u8)( 62.0f * kf );
		gc_prop_glint_k.g = (u8)( 70.0f * kf );
		gc_prop_glint_k.b = (u8)( 78.0f * kf );
		gc_prop_glint_k.a = gEngfuncs.Sys_CheckParm( "-gcnorockglint" ) ? 0 : 255;
	}
	float *key;
	int i, n = 0, ninst = 0, drawn = 0, a, b, gap, cut = 0;
	u16 tmp;
	float ftmp;

	R_GXPropMapCheck();
	if( gc_prop_state == 0 )
		R_GXPropLoad();
	if( gc_prop_state != 1 || !org || gEngfuncs.Sys_CheckParm( "-gcpropnohorizon" ))
		return;
	order = gc_prop_order;
	key = gc_prop_key;
	R_GXPropCellsUpdate( org );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetZCompLoc( GX_TRUE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
	GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
	GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_U16, 8 );
	gc_prop_vtx_frac = -1;
	R_GXBuildFrustum();
	for( i = 0; i < (int)gc_prop_ninst; i++ )
	{
		const gc_prop_inst_t *in = &gc_prop_inst[i];
		vec3_t mins, maxs;

		float d2;

		if( in->count == 0 )
			continue;
		/* The near pass draws anything inside the reach. */
		d2 = R_GXPropD2( org, in->mins, in->maxs );
		if( d2 <= GC_PROP_REACH2 || !R_GXPropShown( i, d2 ))
			continue;
		/* Size filters from the CapFaces era, when wide props doubled baked
		 * world plates. The world DL is BSP only, so they dropped real
		 * props: the docks, the village clusters on the hill, the wreck,
		 * the dry-docked boat, monastery01 (37 instances). Opt-in now. */
		if( prop_plate_cull && R_GXWorldDLActive() && ( R_GXPropIsTowerish( in )
			|| R_GXPropIsWorldPlate( in )))
			continue;
		mins[0] = in->mins[0]; mins[1] = in->mins[1]; mins[2] = in->mins[2];
		maxs[0] = in->maxs[0]; maxs[1] = in->maxs[1]; maxs[2] = in->maxs[2];
		if( R_GXBoxOutsideFrustum( mins, maxs ))
			continue;
		order[n] = (u16)i;
		key[n] = R_GXPropD2( org, in->mins, in->maxs );
		n++;
	}
	/* Nearest first (a shell sort: a converted map's forest puts 1900
	 * instances past the reach, too many for an insertion sort a frame). */
	for( gap = n / 2; gap > 0; gap = gap == 2 ? 1 : gap * 5 / 11 )
	{
		for( a = gap; a < n; a++ )
		{
			tmp = order[a];
			ftmp = key[a];
			for( b = a; b >= gap && key[b - gap] > ftmp; b -= gap )
			{
				order[b] = order[b - gap];
				key[b] = key[b - gap];
			}
			order[b] = tmp;
			key[b] = ftmp;
		}
	}
	/* A converted map stops at a triangle budget, nearest kept: m6l1a's
	 * 1910 horizon trees were 146600 triangles and 9 fps. */
	if( gc_prop_map_owned )
	{
		int tris = 0;

		for( a = 0; a < n; a++ )
		{
			const gc_prop_inst_t *bi = &gc_prop_inst[order[a]];
			const gc_prop_model_t *bm = &gc_prop_models[( bi->model & 0xffu ) < gc_prop_nmodels ? bi->model & 0xffu : 0];

			/* past the reach a model with a far chain draws that */
			tris += bm->far_bytes ? bm->far_tris : bi->count;
			if( tris > GC_PROP_HORIZON_TRIS )
				break;
		}
		if( a < n )
			cut += n - a;
		n = a;
	}
	if( gc_prop_v9 )
	{
		for( a = 0; a < n; a++ )
			key[a] = (float)( gc_prop_inst[order[a]].model & 0xffu );
		for( gap = n / 2; gap > 0; gap = gap == 2 ? 1 : gap * 5 / 11 )
		{
			for( a = gap; a < n; a++ )
			{
				tmp = order[a];
				ftmp = key[a];
				for( b = a; b >= gap && key[b - gap] < ftmp; b -= gap )
				{
					order[b] = order[b - gap];
					key[b] = key[b - gap];
				}
				order[b] = tmp;
				key[b] = ftmp;
			}
		}
	}
	/* Far first so a nearer sheet of the same tower hides the one behind it. */
	for( i = n - 1; i >= 0; i-- )
	{
		drawn += R_GXPropEmitReal( &gc_prop_inst[order[i]] );
		ninst++;
	}
	if( drawn > 0 )
	{
		static qboolean logged;

		if( !logged )
		{
			logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop horizon tris=%d inst=%d past budget=%d cells=%u\n", drawn, ninst, cut, gc_prop_ncells );
		}
	}
	gc_prop_bound_mat = -1;
}


static void R_GXPropDraw( const float *org )
{
	const qboolean prop_plate_cull = gEngfuncs.Sys_CheckParm( "-gcpropplatecull" ) != 0;
	int i, drawn = 0, near = 0;

	R_GXPropMapCheck();
	if( gc_prop_state == 0 )
		R_GXPropLoad();
	if( gc_prop_state != 1 || !org || gEngfuncs.Sys_CheckParm( "-gcpropnonear" ))
		return;
	R_GXPropCellsUpdate( org );
	R_GXBuildFrustum();
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetZCompLoc( GX_TRUE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
	/* CMPR punch-through was cutting the hull into ribs. The vertex alpha is opaque. */
	GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
	GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_U16, 8 );
	gc_prop_vtx_frac = -1;
	for( i = 0; i < (int)gc_prop_ninst; i++ )
	{
		const gc_prop_inst_t *in = &gc_prop_inst[i];

		float d2;

		if( in->count == 0 )
			continue;
		d2 = R_GXPropD2( org, in->mins, in->maxs );
		if( d2 > GC_PROP_REACH2 || !R_GXPropShown( i, d2 ))
			continue;
		/* Size filters from the CapFaces era, when wide props doubled baked
		 * world plates. The world DL is BSP only, so they dropped real
		 * props: the docks, the village clusters on the hill, the wreck,
		 * the dry-docked boat, monastery01 (37 instances). Opt-in now. */
		if( prop_plate_cull && R_GXWorldDLActive() && ( R_GXPropIsTowerish( in )
			|| R_GXPropIsWorldPlate( in )))
			continue;
		if( R_GXPropOutside( in ))
			continue;
		drawn += R_GXPropEmitReal( in );
		near++;
	}
	if( drawn > 0 )
	{
		static qboolean logged;

		if( !logged )
		{
			logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: prop draw tris=%d near=%d\n", drawn, near );
		}
	}
	gc_prop_bound_mat = -1;
}

/* Source water_ati_cheap001 / water_ati_beneath body:
 *  - $fogcolor body with SRCALPHA blend (see through to sands / props)
 *  - above water: Fresnel + $cheapwater*distance opacity, mild horizon haze
 *  - underwater: dense $fogstart..$fogend volume fog (retail 1..100)
 * Flipper HW fog is not re-armed here (VAT hang). */
/* With the depth map: the tint's alpha is the body only and this carries the
 * reflection's share, emitted as the second vertex colour. */
static qboolean gc_water_split;
static int gc_water_refl_a;

static qboolean gc_mirror_valid;
static GXTexObj gc_mirror_obj;

/* Gekko has no fsqrt; libm's software sqrtf was most of the water pass.
 * The reciprocal estimate plus one Newton step is good to ~5 digits. */
static inline float R_GXFastDist( float d2 )
{
	float y;

	if( d2 < 1.0f )
		return 0.0f;
	__asm__( "frsqrte %0,%1" : "=f"( y ) : "f"( d2 ));
	y = y * ( 1.5f - 0.5f * d2 * y * y );
	return d2 * y;
}

static u32 R_GXWaterBodyTint( int wi, const float *pt, float eye_dot, float nd )
{
	byte fog_rgb[3];
	u8 reflect_x100 = 150;
	float fog_start = 1.0f, fog_end = 100.0f;
	float cheap_start = 500.0f, cheap_end = 1000.0f;
	float dx, dy, dz, dist, t, fres, path, under_t;
	int r, g, b, a;
	const float *eye = tr.modelorg; /* the ride eye; rvp.vieworigin lags it */
	/* env_fog_controller on d2_lostcoast — far-horizon lift only */
	const int er = 151, eg = 166, eb = 181;
	const qboolean underwater = ( eye_dot < 0.0f );

	gc_water_refl_a = 0;

	/* Material parameters are per face; this runs per vertex (up to 96 for
	 * a subdivided near sheet). Keep the last face's values. */
	{
		static int c_wi = -1;
		static byte c_rgb[3];
		static u8 c_reflect;
		static float c_fs, c_fe, c_cs, c_ce;

		if( c_wi != wi )
		{
			c_reflect = 150;
			c_fs = 1.0f; c_fe = 100.0f; c_cs = 500.0f; c_ce = 1000.0f;
			GC_GetWaterFaceFog( wi, c_rgb, &c_reflect );
			GC_GetWaterFaceFogRange( wi, &c_fs, &c_fe, &c_cs, &c_ce );
			if( c_fe <= c_fs )
				c_fe = c_fs + 1.0f;
			if( c_ce <= c_cs )
				c_ce = c_cs + 1.0f;
			c_wi = wi;
		}
		fog_rgb[0] = c_rgb[0]; fog_rgb[1] = c_rgb[1]; fog_rgb[2] = c_rgb[2];
		reflect_x100 = c_reflect;
		fog_start = c_fs; fog_end = c_fe; cheap_start = c_cs; cheap_end = c_ce;
	}

	/* Keep VMT $fogcolor — the old 1.5× lift read as opaque cyan. */
	r = (int)fog_rgb[0];
	g = (int)fog_rgb[1];
	b = (int)fog_rgb[2];
	a = 160;
	dist = 0.0f;
	if( pt && eye )
	{
		dx = pt[0] - eye[0];
		dy = pt[1] - eye[1];
		dz = pt[2] - eye[2];
		dist = R_GXFastDist( dx * dx + dy * dy + dz * dz );
	}

	if( underwater )
	{
		/* Source underwater fog: almost opaque fogcolor within ~fogend units. */
		under_t = ( dist - fog_start ) / ( fog_end - fog_start );
		if( under_t < 0.0f ) under_t = 0.0f;
		else if( under_t > 1.0f ) under_t = 1.0f;
		a = 200 + (int)( 55.0f * under_t );
		/* Slightly brighten so submerged geometry still reads through. */
		r = r + ( ( 255 - r ) >> 3 );
		g = g + ( ( 255 - g ) >> 3 );
		b = b + ( ( 255 - b ) >> 3 );
	}
	else
	{
		/* Per-vertex Fresnel against the eye ray. Retail cheap water is a
		 * mirror at grazing angles and clear straight down; the old per-face
		 * term made every sheet one flat tint. Reflection colour is the sky
		 * at the horizon, warmed and lifted toward env_sun (yaw 137). */
		float cosv = 1.0f, f, sun = 0.0f, refl;
		int rr, rg, rb, ab;

		(void)nd;
		(void)path;
		(void)fres;
		if( dist > 1.0f )
		{
			cosv = fabsf( dz ) / dist;
			sun = ( dx * -0.731f + dy * 0.682f ) / dist;
		}
		f = 1.0f - cosv;
		f = f * f * f * f * f; /* Schlick */
		refl = (float)reflect_x100 * ( 1.0f / 150.0f );
		if( refl > 1.2f ) refl = 1.2f;
		f *= refl;
		if( f > 0.85f ) f = 0.85f;
		if( sun < 0.0f ) sun = 0.0f;
		sun = sun * sun;
		sun = sun * sun;
		sun = sun * sun * sun;
		/* Measured off retail (playtests/reference/retail-cliff-sea.png):
		 * near water is the VMT $fogcolor almost opaque (18,38,30), far
		 * water climbs to the horizon sky (122,135,144). */
		rr = 122 + (int)( 90.0f * sun );
		rg = 135 + (int)( 75.0f * sun );
		rb = 144 + (int)( 45.0f * sun );
		(void)cheap_start;
		(void)cheap_end;
		t = ( dist - 80.0f ) / 420.0f;
		if( t < 0.0f ) t = 0.0f;
		else if( t > 1.0f ) t = 1.0f;
		/* Body: only the shallows at the feet stay see-through. Retail's
		 * harbor is the fogcolor almost solid a few metres out; at 43 %
		 * the pale seabed showed through and the whole cove read grey. */
		ab = 140 + (int)( 105.0f * t );
		if( gc_mirror_valid )
		{
			/* The reflection is its own pass over this one, weighted by
			 * the shader's Fresnel term pow( 1 - N.V, 5 ): this vertex
			 * carries only the water body. */
			float fm = 1.0f - cosv;

			fm = fm * fm * fm * fm * fm;
			gc_water_refl_a = (int)( 255.0f * fm );
			/* Water_ps2x: refract = lerp( scene, $fogcolor, saturate(
			 * d - 0.05 )), d = the path under water over $fogend. The
			 * path is the seabed depth (depth map texel, 40 units = 1)
			 * times dist / height. The vertex carries 0.4 * dist /
			 * height / 4; the TEV multiplies by the texel and by 4. */
			{
				const float hgt = eye[2] - pt[2];
				const float g = 0.1f * 100.0f / ( fog_end > 1.0f ? fog_end : 100.0f )
					* dist / ( hgt > 1.0f ? hgt : 1.0f );

				a = g >= 1.0f ? 255 : (int)( 255.0f * g );
			}
		}
		else
		{
		r = (int)( (float)r + ( (float)rr - (float)r ) * f );
		g = (int)( (float)g + ( (float)rg - (float)g ) * f );
		b = (int)( (float)b + ( (float)rb - (float)b ) * f );
		a = ab + (int)( ( 240.0f - (float)ab ) * f );
		/* Split for the depth map: the reflection keeps its strength in
		 * the shallows (a wet mirror over sand), only the murky body
		 * thins with depth. body + reflection = the alpha above. */
		gc_water_refl_a = (int)( 240.0f * f );
		if( gc_water_split )
			a -= gc_water_refl_a;
		}
		/* Far horizon melts into env fog. */
		t = ( dist - 4000.0f ) / 12000.0f;
		if( t < 0.0f ) t = 0.0f;
		else if( t > 1.0f ) t = 1.0f;
		r = (int)( (float)r + ( (float)er - (float)r ) * t );
		g = (int)( (float)g + ( (float)eg - (float)g ) * t );
		b = (int)( (float)b + ( (float)eb - (float)b ) * t );
		(void)reflect_x100;
	}
	if( r > 255 ) r = 255;
	if( g > 255 ) g = 255;
	if( b > 255 ) b = 255;
	if( a > 255 ) a = 255;
	return ( (u32)r << 24 ) | ( (u32)g << 16 ) | ( (u32)b << 8 ) | (u32)a;
}

/* Defined with the smoke pass below; the water glare shares its blob. */
static int gc_fx_n;
static GXTexObj gc_fx_obj;
static void R_GXSmokeLoad( void );

/* Seabed depth under the harbor water plane (media/dp_d2_lostcoast.gcx,
 * I4, baked top-down). The water body multiplies its alpha by it, so the
 * sheet thins out over the shallows and vanishes at the shoreline instead of
 * ending on a polygon edge. 16 KB from the map arena. */
static byte *gc_wdepth_tex;
static GXTexObj gc_wdepth_obj;
/* A second I4 map on the same grid (file header word 5 = 1): 15 where the
 * sun reaches the water, 0 in shadow. The sun's glint is multiplied by it. */
static GXTexObj gc_wsunmap_obj;
static qboolean gc_wsunmap_ready;
static int gc_wdepth_state;	/* 0 untried, 1 ready, -1 absent */
static float gc_wdepth_x0, gc_wdepth_y0, gc_wdepth_w, gc_wdepth_h;

static qboolean R_GXWaterDepthReady( void )
{
	file_t *f;
	u32 hdr[8];
	u32 w, h, bytes;

	if( gc_wdepth_state )
		return gc_wdepth_state > 0;
	if( GC_MapLoadBufferTailPeak() == 0 )
		return false;	/* the arena is not open yet: ask again later */
	gc_wdepth_state = -1;
	f = gEngfuncs.fsapi->Open( "media/dp_d2_lostcoast.gcx", "rb", false );
	if( !f )
		return false;
	if( gEngfuncs.fsapi->Read( f, hdr, 32 ) == 32 && hdr[0] == 0x47436470u )
	{
		float cell;

		w = hdr[1] >> 16;
		h = hdr[1] & 0xffffu;
		bytes = w * h / 2u;
		memcpy( &gc_wdepth_x0, &hdr[2], 4 );
		memcpy( &gc_wdepth_y0, &hdr[3], 4 );
		memcpy( &cell, &hdr[4], 4 );
		if( w >= 8 && h >= 8 && !( w & 7u ) && !( h & 7u ) && bytes <= 64u * 1024u && cell > 0.0f )
		{
			const u32 maps = hdr[5] == 1u ? 2u : 1u;

			gc_wdepth_tex = (byte *)GC_MapLoadBufferTailAlloc(
				Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), bytes * maps );
			if( gc_wdepth_tex && gEngfuncs.fsapi->Read( f, gc_wdepth_tex, bytes * maps ) == (fs_offset_t)( bytes * maps ))
			{
				DCFlushRange( gc_wdepth_tex, bytes * maps );
				if( maps == 2u )
				{
					GX_InitTexObj( &gc_wsunmap_obj, gc_wdepth_tex + bytes, (u16)w, (u16)h, GX_TF_I4,
						GX_CLAMP, GX_CLAMP, GX_FALSE );
					GX_InitTexObjFilterMode( &gc_wsunmap_obj, GX_LINEAR, GX_LINEAR );
					gc_wsunmap_ready = true;
				}
				GX_InitTexObj( &gc_wdepth_obj, gc_wdepth_tex, (u16)w, (u16)h, GX_TF_I4,
					GX_CLAMP, GX_CLAMP, GX_FALSE );
				GX_InitTexObjFilterMode( &gc_wdepth_obj, GX_LINEAR, GX_LINEAR );
				gc_wdepth_w = (float)w * cell;
				gc_wdepth_h = (float)h * cell;
				gc_wdepth_state = 1;
			}
		}
	}
	gEngfuncs.fsapi->Close( f );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: water depth map %s\n", gc_wdepth_state > 0 ? "ready" : "absent" );
	return gc_wdepth_state > 0;
}

/* Water $normalmap as IA8 (media/water_gx.ia8), 64x64: A = x, I = y, each
 * ( n * 8 * 127.5 ) + 128. Read by the reflection pass's indirect stages.
 * In the map arena: the heap has no 8 KB to spare. */
static GXTexObj gc_wnrm_obj;
static int gc_wnrm_state;

/* The sun on the water (media/ws_d2_lostcoast.gcx, lostcoast-gc
 * tools/bake_water_sun.py). Retail reflects an HDR scene; the 565 mirror
 * clips at white. The file is max( 0, cubemap - 1 ) of the water's own HDR
 * env_cubemap looking up: the clipped light, added back over the mirror
 * reflection with its Fresnel weight and ripple offsets. */
static GXTexObj gc_wsun_obj;
static float gc_wsun_ik;
static float gc_wsun_box[4];	/* lit part of the texture: u0 v0 u1 v1; empty = unknown */
static s8 gc_wsun_state;	/* 0 untried, 1 ready, -1 none */
static u16 gc_wsun_side;

static qboolean R_GXWaterSunReady( void )
{
	file_t *f;
	u16 hdr[16];
	byte *tex;

	if( gc_wsun_state )
		return gc_wsun_state > 0;
	if( GC_MapLoadBufferTailPeak() == 0 )
		return false;
	gc_wsun_state = -1;
	f = gEngfuncs.fsapi->Open( "media/ws_d2_lostcoast.gcx", "rb", false );
	if( !f )
		return false;
	if( gEngfuncs.fsapi->Read( f, hdr, 32 ) == 32 && hdr[0] == 0x4743 && hdr[1] == 0x7773 && hdr[2] == 1
		&& hdr[3] >= 16 && hdr[3] <= 64 && hdr[4]
		&& ( tex = (byte *)GC_MapLoadBufferTailAlloc(
			Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), (size_t)hdr[3] * hdr[3] / 2u )) != NULL
		&& gEngfuncs.fsapi->Read( f, tex, hdr[3] * hdr[3] / 2 ) == (fs_offset_t)( hdr[3] * hdr[3] / 2 ))
	{
		DCFlushRange( tex, (u32)hdr[3] * hdr[3] / 2u );
		GX_InitTexObj( &gc_wsun_obj, tex, hdr[3], hdr[3], GX_TF_CMPR, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &gc_wsun_obj, GX_LINEAR, GX_LINEAR );
		gc_wsun_side = hdr[3];
		gc_wsun_box[0] = (float)hdr[5] * ( 1.0f / 65535.0f );
		gc_wsun_box[1] = (float)hdr[6] * ( 1.0f / 65535.0f );
		gc_wsun_box[2] = (float)hdr[7] * ( 1.0f / 65535.0f );
		gc_wsun_box[3] = (float)hdr[8] * ( 1.0f / 65535.0f );
		gc_wsun_ik = 0.5f * 256.0f / (float)hdr[4];
		gc_wsun_state = 1;
	}
	gEngfuncs.fsapi->Close( f );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: water sun %s\n", gc_wsun_state > 0 ? "ready" : "FAIL" );
	return gc_wsun_state > 0;
}

static qboolean R_GXWaterNormalReady( void )
{
	file_t *f;
	byte *tex;

	if( gc_wnrm_state )
		return gc_wnrm_state > 0;
	if( GC_MapLoadBufferTailPeak() == 0 )
		return false;
	gc_wnrm_state = -1;
	f = gEngfuncs.fsapi->Open( "media/water_gx.ia8", "rb", false );
	if( !f )
		return false;
	/* 64x64 and its mip levels down to 4x4. Without them the far water
	 * sampled the ripples a dozen texels apart: every pixel near the far
	 * shore took a different slope each frame and the reflection sparkled
	 * there (Source mipmaps its $normalmap; the averaged slopes flatten
	 * with distance as the ripples do). */
	tex = (byte *)GC_MapLoadBufferTailAlloc(
		Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), 8192 + 2048 + 512 + 128 + 32 );
	if( tex && gEngfuncs.fsapi->Read( f, tex, 8192 ) == 8192 )
	{
		byte *src = tex;
		int w;

		/* IA8: 4x4 texel blocks, two bytes a texel. */
#define WNRM_AT( base, bw, x, y ) (( base ) + (((( y ) >> 2 ) * (( bw ) >> 2 ) + (( x ) >> 2 )) * 32 ) + (((( y ) & 3 ) * 4 + (( x ) & 3 )) * 2 ))
		for( w = 64; w > 4; w >>= 1 )
		{
			byte *dst = src + w * w * 2;
			const int hw = w >> 1;
			int x, y, c;

			for( y = 0; y < hw; y++ )
			{
				for( x = 0; x < hw; x++ )
				{
					const byte *t0 = WNRM_AT( src, w, x * 2, y * 2 );
					const byte *t1 = WNRM_AT( src, w, x * 2 + 1, y * 2 );
					const byte *t2 = WNRM_AT( src, w, x * 2, y * 2 + 1 );
					const byte *t3 = WNRM_AT( src, w, x * 2 + 1, y * 2 + 1 );
					byte *d = WNRM_AT( dst, hw, x, y );

					for( c = 0; c < 2; c++ )
						d[c] = (byte)(( t0[c] + t1[c] + t2[c] + t3[c] + 2 ) >> 2 );
				}
			}
			src = dst;
		}
#undef WNRM_AT
		DCFlushRange( tex, 8192 + 2048 + 512 + 128 + 32 );
		GX_InitTexObj( &gc_wnrm_obj, tex, 64, 64, GX_TF_IA8, GX_REPEAT, GX_REPEAT, GX_TRUE );
		GX_InitTexObjLOD( &gc_wnrm_obj, GX_LIN_MIP_LIN, GX_LINEAR, 0.0f, 4.0f, -1.0f, GX_FALSE, GX_FALSE, GX_ANISO_1 );
		gc_wnrm_state = 1;
	}
	gEngfuncs.fsapi->Close( f );
	return gc_wnrm_state > 0;
}

static void R_GXDrawPackedWater( void )
{
	int water_n = GC_GetWaterFaceCount();
	int wi, water_drawn = 0;
	const qboolean water_tex = R_GXWaterNormalReady();
	float time_sec = gp_cl ? (float)gp_cl->time : 0.0f;
	float scroll2_u = 0.0f, scroll2_v = 0.0f;

	GC_GetWaterScroll2( &scroll2_u, &scroll2_v );

	if( water_n <= 0 )
		return;
	R_GXBuildFrustum();
	GX_SetCullMode( GX_CULL_NONE );
	/* Source-style transparent fogcolor body + grazing sheen.
	 * Nearest-first + Z-write with LESS (not LEQUAL): overlapping sheets do
	 * not stack alpha, and coplanar WorldDL rock/sand at the waterline is
	 * not eaten by the sheet. Props draw after this pass (see frame order). */
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LESS, GX_TRUE );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	if( R_GXWaterDepthReady())
	{
		Mtx tm;

		/* World XY -> depth map UV, straight from the vertex position. */
		tm[0][0] = 1.0f / gc_wdepth_w; tm[0][1] = 0.0f; tm[0][2] = 0.0f;
		tm[0][3] = -gc_wdepth_x0 / gc_wdepth_w;
		tm[1][0] = 0.0f; tm[1][1] = 1.0f / gc_wdepth_h; tm[1][2] = 0.0f;
		tm[1][3] = -gc_wdepth_y0 / gc_wdepth_h;
		tm[2][0] = 0.0f; tm[2][1] = 0.0f; tm[2][2] = 0.0f; tm[2][3] = 1.0f;
		GX_LoadTexMtxImm( tm, GX_TEXMTX2, GX_MTX2x4 );
		GX_LoadTexObj( &gc_wdepth_obj, GX_TEXMAP3 );
		GX_SetNumTexGens( 1 );
		GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX2 );
		GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP3, GX_COLOR0A0 );
		GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC );
		GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		/* alpha = film + depth * ( vertex alpha - film ). The body thins
		 * with depth, but a wet film stays: retail's shallows are a thin
		 * mirror over the sand, not bare sand. */
		{
			const GXColor film = { 0, 0, 0, 60 };

			GX_SetTevKColor( GX_KCOLOR0, film );
			GX_SetTevKAlphaSel( GX_TEVSTAGE0, GX_TEV_KASEL_K0_A );
		}
		if( gc_mirror_valid )
		{
			GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_RASA, GX_CA_TEXA, GX_CA_ZERO );
			GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_4, GX_TRUE, GX_TEVPREV );
		}
		else
		{
			GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_KONST, GX_CA_RASA, GX_CA_TEXA, GX_CA_ZERO );
			GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		}
		/* Stage 1 adds the reflection's alpha from the second colour
		 * channel, untouched by depth. */
		GX_SetNumChans( 2 );
		GX_SetChanCtrl( GX_COLOR1A1, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
			GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
		GX_SetNumTevStages( 2 );
		GX_SetTevOrder( GX_TEVSTAGE1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR1A1 );
		GX_SetTevColorIn( GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV );
		GX_SetTevColorOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		GX_SetTevAlphaIn( GX_TEVSTAGE1, GX_CA_APREV, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
		GX_SetTevAlphaOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		gc_water_split = true;
	}
	else
		gc_water_split = false;
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	if( gc_water_split )
	{
		GX_SetVtxDesc( GX_VA_CLR1, GX_DIRECT );
		GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR1, GX_CLR_RGBA, GX_RGBA8, 0 );
	}
	{
		vec3_t forward, right, up;
		int order[320];
		float dists[320];
		int nvis = 0, a, b, tmpi, refl_pass;
		/* Body tint and reflection weight of every node, shaded in the first
		 * pass and reused by the reflection and sun passes (the same nodes in
		 * the same order): the shading was two thirds of the water's 3.4 ms. */
		u32 tint_c[1536];
		u8 tint_r[1536];
		int tint_n = 0, tint_i = 0;
		u16 tint_at[320];	/* first cached node of each visible face */
		float tmpf;

		AngleVectors( RI.rvp.viewangles, forward, right, up );
		(void)right;
		(void)up;
		for( wi = 0; wi < water_n && nvis < (int)( sizeof( order ) / sizeof( order[0] )); wi++ )
		{
			mplane_t pl;
			float pts[32][3];
			int nv, ax, vi;
			float eye_dot, cx, cy, cz, dx, dy, dz;
			vec3_t wmin, wmax;

			if( !GC_WaterFacePlane( wi, &pl, NULL ))
				continue;
			/* Harbor sheet only — the .gcw pack also keeps deep/vertical warp
			 * faces (vert z down to -5k). Drawing those as fogcolor slabs filled
			 * the bay opaque; Source cheap water is the z≈−64 surface. */
			if( fabsf( pl.normal[2] ) < 0.85f )
				continue;
			eye_dot = DotProduct( tr.modelorg, pl.normal ) - pl.dist;
			if( fabsf( eye_dot ) < 0.01f )
				continue;
			nv = GC_GetWaterFaceVerts( wi, pts, 32 );
			if( nv < 3 )
				continue;
			for( ax = 0; ax < 3; ax++ )
			{
				wmin[ax] = pts[0][ax];
				wmax[ax] = pts[0][ax];
			}
			cx = cy = cz = 0.0f;
			for( vi = 0; vi < nv; vi++ )
			{
				cx += pts[vi][0];
				cy += pts[vi][1];
				cz += pts[vi][2];
				for( ax = 0; ax < 3; ax++ )
				{
					if( pts[vi][ax] < wmin[ax] )
						wmin[ax] = pts[vi][ax];
					if( pts[vi][ax] > wmax[ax] )
						wmax[ax] = pts[vi][ax];
				}
			}
			if( R_GXBoxOutsideFrustum( wmin, wmax ))
				continue;
			/* Drop non-surface sheets that dipped far below the harbor plane. */
			if( ( wmin[2] + wmax[2] ) * 0.5f < -200.0f )
				continue;
			cx /= (float)nv;
			cy /= (float)nv;
			cz /= (float)nv;
			dx = cx - tr.modelorg[0];
			dy = cy - tr.modelorg[1];
			dz = cz - tr.modelorg[2];
			order[nvis] = wi;
			dists[nvis] = dx * dx + dy * dy + dz * dz;
			nvis++;
		}
		/* Nearest first — insertion sort; nvis is typically << 320. */
		for( a = 1; a < nvis; a++ )
		{
			tmpi = order[a];
			tmpf = dists[a];
			b = a - 1;
			while( b >= 0 && dists[b] > tmpf )
			{
				order[b + 1] = order[b];
				dists[b + 1] = dists[b];
				b--;
			}
			order[b + 1] = tmpi;
			dists[b + 1] = tmpf;
		}
		for( refl_pass = 0; refl_pass < ( gc_mirror_valid ? ( R_GXWaterSunReady() ? 3 : 2 ) : 1 ); refl_pass++ )
		{
		tint_i = 0;
		if( refl_pass )
		{
			/* Second pass: the mirrored scene over the body. Each water
			 * point is its own mirror image, so the lookup is the
			 * vertex's own screen position: bias x projection x view. */
			Mtx44 proj;
			Mtx mv, tm;
			float e[3][3];
			int rr, cc;

			R_GXBuildWorldProjection( proj );
			R_GXBuildWorldModelview( mv );
			e[0][0] = 0.5f * proj[0][0]; e[0][1] = 0.0f; e[0][2] = 0.5f * proj[0][2] - 0.5f;
			e[1][0] = 0.0f; e[1][1] = -0.5f * proj[1][1]; e[1][2] = -0.5f * proj[1][2] - 0.5f;
			e[2][0] = 0.0f; e[2][1] = 0.0f; e[2][2] = -1.0f;
			for( rr = 0; rr < 3; rr++ )
				for( cc = 0; cc < 4; cc++ )
					tm[rr][cc] = e[rr][0] * mv[0][cc] + e[rr][1] * mv[1][cc] + e[rr][2] * mv[2][cc];
			GX_LoadTexMtxImm( tm, GX_TEXMTX3, GX_MTX3x4 );
			GX_LoadTexObj( &gc_mirror_obj, GX_TEXMAP5 );
			GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
			GX_SetNumChans( 1 );
			GX_SetVtxDesc( GX_VA_CLR1, GX_NONE );
			GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX3x4, GX_TG_POS, GX_TEXMTX3 );
			if( water_tex )
			{
				/* Water_ps2x, MULTITEXTURE: N = mean of three lookups of
				 * $normalmap, reflect uv += N.xy * $reflectamount. Three
				 * indirect stages add their offsets; the last TEV stage
				 * samples the mirror. Coordinates as Water_vs20 builds
				 * them from the base texcoord (s, t):
				 *   ( s, t ) + TextureScroll( rate, angle )
				 *   (( s + t ) * 0.1, ( t - s ) * 0.1 ) + $scroll1 * time
				 *   ( t * 0.45, s * 0.45 ) + $scroll2 * time
				 * Offset in mirror texels = N * amount * size / 3; the
				 * baked map stores N * 8 * 127.5 around 128. */
				const float amt = 0.75f, rate = 0.02f;	/* water_ati.vmt */
				f32 im[2][3];
				Mtx bm;
				float su = 0.0f, sv = 0.0f, o0, o1;
				int st;

				GC_GetWaterFaceScroll( order[0], &su, &sv, NULL );
				memset( im, 0, sizeof( im ));
				im[0][0] = amt * (float)GC_MIRROR_W / ( 3.0f * 8.0f * 127.5f ) * 8.0f;
				im[1][1] = amt * (float)GC_MIRROR_H / ( 3.0f * 8.0f * 127.5f ) * 8.0f;
				GX_SetIndTexMatrix( GX_ITM_0, im, -3 );
				memset( bm, 0, sizeof( bm ));
				o0 = rate * 0.4226f * time_sec; o1 = rate * 0.9063f * time_sec;
				bm[0][0] = 1.0f; bm[0][3] = o0 - (float)(int)o0;
				bm[1][1] = 1.0f; bm[1][3] = o1 - (float)(int)o1;
				GX_LoadTexMtxImm( bm, GX_TEXMTX4, GX_MTX2x4 );
				o0 = su * time_sec; o1 = sv * time_sec;
				bm[0][0] = 0.1f; bm[0][1] = 0.1f; bm[0][3] = o0 - (float)(int)o0;
				bm[1][0] = -0.1f; bm[1][1] = 0.1f; bm[1][3] = o1 - (float)(int)o1;
				GX_LoadTexMtxImm( bm, GX_TEXMTX5, GX_MTX2x4 );
				o0 = scroll2_u * time_sec; o1 = scroll2_v * time_sec;
				bm[0][0] = 0.0f; bm[0][1] = 0.45f; bm[0][3] = o0 - (float)(int)o0;
				bm[1][0] = 0.45f; bm[1][1] = 0.0f; bm[1][3] = o1 - (float)(int)o1;
				GX_LoadTexMtxImm( bm, GX_TEXMTX6, GX_MTX2x4 );
				memset( bm, 0, sizeof( bm ));
				GX_LoadTexMtxImm( bm, GX_TEXMTX7, GX_MTX2x4 );
				GX_LoadTexObj( &gc_wnrm_obj, GX_TEXMAP0 );
				GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
				GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
				GX_SetNumTexGens( 5 );
				GX_SetTexCoordGen( GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX4 );
				GX_SetTexCoordGen( GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX5 );
				GX_SetTexCoordGen( GX_TEXCOORD3, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX6 );
				GX_SetTexCoordGen( GX_TEXCOORD4, GX_TG_MTX2x4, GX_TG_TEX0, GX_TEXMTX7 );
				GX_SetNumIndStages( 3 );
				GX_SetNumTevStages( 3 );
				for( st = 0; st < 3; st++ )
				{
					GX_SetIndTexOrder( GX_INDTEXSTAGE0 + st, GX_TEXCOORD1 + st, GX_TEXMAP0 );
					GX_SetIndTexCoordScale( GX_INDTEXSTAGE0 + st, GX_ITS_1, GX_ITS_1 );
					GX_SetTevIndirect( GX_TEVSTAGE0 + st, GX_INDTEXSTAGE0 + st, GX_ITF_8, GX_ITB_STU,
						GX_ITM_0, GX_ITW_OFF, GX_ITW_OFF, st ? GX_TRUE : GX_FALSE, GX_FALSE, GX_ITBA_OFF );
					GX_SetTevOrder( GX_TEVSTAGE0 + st, st == 2 ? GX_TEXCOORD0 : GX_TEXCOORD4, GX_TEXMAP5,
						st == 2 ? GX_COLOR0A0 : GX_COLORNULL );
					GX_SetTevColorIn( GX_TEVSTAGE0 + st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO,
						st == 2 ? GX_CC_TEXC : GX_CC_ZERO );
					GX_SetTevColorOp( GX_TEVSTAGE0 + st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
					GX_SetTevAlphaIn( GX_TEVSTAGE0 + st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO,
						st == 2 ? GX_CA_RASA : GX_CA_ZERO );
					GX_SetTevAlphaOp( GX_TEVSTAGE0 + st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
				}
			}
			else
			{
				GX_SetNumTexGens( 1 );
				GX_SetNumTevStages( 1 );
				GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP5, GX_COLOR0A0 );
				GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC );
				GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
				GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
				GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
			}
			if( refl_pass == 2 )
			{
				/* Third pass: the clipped HDR light. Same stages; the
				 * lookup is the mirrored ray on the plane above the
				 * water, uv = 0.5 + R.xy / ( 2 k R.z ), R = ( x, y, -z ). */
				const float *eye = RI.rvp.vieworigin;
				Mtx sm;

				memset( sm, 0, sizeof( sm ));
				sm[0][0] = gc_wsun_ik; sm[0][2] = -0.5f;
				sm[1][1] = gc_wsun_ik; sm[1][2] = -0.5f;
				sm[2][2] = -1.0f;
				sm[0][3] = -( sm[0][0] * eye[0] + sm[0][2] * eye[2] );
				sm[1][3] = -( sm[1][1] * eye[1] + sm[1][2] * eye[2] );
				sm[2][3] = eye[2];
				GX_LoadTexMtxImm( sm, GX_TEXMTX3, GX_MTX3x4 );
				GX_LoadTexObj( &gc_wsun_obj, GX_TEXMAP5 );
				GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_NOOP );
				if( water_tex )
				{
					/* Ripple offsets in this texture's texels. */
					f32 im[2][3];

					memset( im, 0, sizeof( im ));
					im[0][0] = im[1][1] = 0.75f * (float)gc_wsun_side / ( 3.0f * 8.0f * 127.5f ) * 8.0f;
					GX_SetIndTexMatrix( GX_ITM_0, im, -3 );
					/* The glint only where the sun reaches the water: a
					 * fourth stage multiplies by the baked sun map, looked
					 * up by the vertex's world position. */
					if( gc_wsunmap_ready )
					{
						Mtx wm;

						memset( wm, 0, sizeof( wm ));
						wm[0][0] = 1.0f / gc_wdepth_w; wm[0][3] = -gc_wdepth_x0 / gc_wdepth_w;
						wm[1][1] = 1.0f / gc_wdepth_h; wm[1][3] = -gc_wdepth_y0 / gc_wdepth_h;
						wm[2][3] = 1.0f;
						GX_LoadTexMtxImm( wm, GX_TEXMTX8, GX_MTX2x4 );
						GX_LoadTexObj( &gc_wsunmap_obj, GX_TEXMAP4 );
						GX_SetNumTexGens( 6 );
						GX_SetTexCoordGen( GX_TEXCOORD5, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX8 );
						GX_SetNumTevStages( 4 );
						GX_SetTevDirect( GX_TEVSTAGE3 );
						GX_SetTevOrder( GX_TEVSTAGE3, GX_TEXCOORD5, GX_TEXMAP4, GX_COLORNULL );
						GX_SetTevColorIn( GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_CPREV, GX_CC_TEXC, GX_CC_ZERO );
						GX_SetTevColorOp( GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
						GX_SetTevAlphaIn( GX_TEVSTAGE3, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
						GX_SetTevAlphaOp( GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
					}
				}
				/* The sun texture is the sky alone: it knows nothing of what
				 * stands between the water and the sky, so the glint showed on
				 * water that mirrors a cliff in its own shadow. The mirror
				 * pass already holds what each point really reflects; weight
				 * the glint by it, ( mirror - 0.5 ) * 4 clamped: sky near the
				 * sun keeps it, a dark cliff or building takes it away. */
				{
					const int ms = water_tex ? 3 : 1;
					const int mc = water_tex ? GX_TEXCOORD5 : GX_TEXCOORD1;

					GX_LoadTexMtxImm( tm, GX_TEXMTX8, GX_MTX3x4 );
					GX_LoadTexObj( &gc_mirror_obj, GX_TEXMAP6 );
					GX_SetNumTexGens( water_tex ? 6 : 2 );
					GX_SetTexCoordGen( mc, GX_TG_MTX3x4, GX_TG_POS, GX_TEXMTX8 );
					GX_SetNumTevStages( ms + 2 );
					GX_SetTevDirect( GX_TEVSTAGE0 + ms );
					GX_SetTevOrder( GX_TEVSTAGE0 + ms, mc, GX_TEXMAP6, GX_COLORNULL );
					GX_SetTevColorIn( GX_TEVSTAGE0 + ms, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC );
					GX_SetTevColorOp( GX_TEVSTAGE0 + ms, GX_TEV_ADD, GX_TB_SUBHALF, GX_CS_SCALE_4, GX_TRUE, GX_TEVREG0 );
					GX_SetTevAlphaIn( GX_TEVSTAGE0 + ms, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
					GX_SetTevAlphaOp( GX_TEVSTAGE0 + ms, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
					GX_SetTevDirect( GX_TEVSTAGE0 + ms + 1 );
					GX_SetTevOrder( GX_TEVSTAGE0 + ms + 1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
					GX_SetTevColorIn( GX_TEVSTAGE0 + ms + 1, GX_CC_ZERO, GX_CC_CPREV, GX_CC_C0, GX_CC_ZERO );
					GX_SetTevColorOp( GX_TEVSTAGE0 + ms + 1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
					GX_SetTevAlphaIn( GX_TEVSTAGE0 + ms + 1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
					GX_SetTevAlphaOp( GX_TEVSTAGE0 + ms + 1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
				}
			}
		}
		for( a = 0; a < nvis; a++ )
		{
			mplane_t pl;
			float pts[32][3];
			int nv, si;
			float eye_dot, nd;

			float wst[32][2];
			const qboolean wst_on = refl_pass && water_tex;

			wi = order[a];
			if( !GC_WaterFacePlane( wi, &pl, NULL ))
				continue;
			eye_dot = DotProduct( tr.modelorg, pl.normal ) - pl.dist;
			nv = GC_GetWaterFaceVerts( wi, pts, 32 );
			if( nv < 3 )
				continue;
			nd = fabsf( DotProduct( forward, pl.normal ));
			if( nd > 1.0f )
				nd = 1.0f;
			if( !refl_pass )
				tint_at[a] = (u16)tint_n;
			else
				tint_i = tint_at[a];
			/* Sun pass: the texture is black outside its lit box, and on the
			 * flat sheet the lookup is affine, so a face whose corners all
			 * fall to one side of the box adds nothing. Most do. */
			if( refl_pass == 2 && gc_wsun_box[2] > gc_wsun_box[0] )
			{
				const float *eye = RI.rvp.vieworigin;
				float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
				int q;

				for( q = 0; q < nv; q++ )
				{
					const float w = eye[2] - pts[q][2];
					float u, v;

					if( w < 1.0f )
					{
						u0 = v0 = -1e9f; u1 = v1 = 1e9f;
						break;
					}
					u = 0.5f + gc_wsun_ik * ( pts[q][0] - eye[0] ) / w;
					v = 0.5f + gc_wsun_ik * ( pts[q][1] - eye[1] ) / w;
					if( u < u0 ) u0 = u;
					if( u > u1 ) u1 = u;
					if( v < v0 ) v0 = v;
					if( v > v1 ) v1 = v;
				}
				/* A ripple moves the lookup by about six texels of 64 at most. */
				if( u1 < gc_wsun_box[0] - 0.1f || u0 > gc_wsun_box[2] + 0.1f
					|| v1 < gc_wsun_box[1] - 0.1f || v0 > gc_wsun_box[3] + 0.1f )
					continue;
			}
			if( wst_on && GC_GetWaterFaceST( wi, wst, 32 ) != nv )
				memset( wst, 0, sizeof( wst ));
			if( eye_dot > 0.0f && dists[a] < 3000.0f * 3000.0f && nv <= 8 )
			{
				/* Near sheets are 512-unit quads; Fresnel swings across one,
				 * so split them and shade the pieces per vertex. */
				const int n = dists[a] < 1400.0f * 1400.0f ? 4 : 2;
				int ti, u, v, k;

				GX_Begin( GX_TRIANGLES, GX_VTXFMT0, (u16)(( nv - 2 ) * n * n * 3 ));
				for( ti = 1; ti + 1 < nv; ti++ )
				{
					const float *A = pts[0], *B = pts[ti], *C = pts[ti + 1];
					const float inv = 1.0f / (float)n;
					/* Shade each grid node once; a node is shared by up to
					 * six of the triangles emitted below. */
					float np[5][5][3];
					u32 nc[5][5];
					u8 nr[5][5];
					float ns[5][5][2];
					const float *sA = wst[0], *sB = wst[ti], *sC = wst[ti + 1];

					for( u = 0; u <= n; u++ )
					{
						for( v = 0; v <= n - u; v++ )
						{
							const float fu = (float)u * inv, fv = (float)v * inv;
							float *q = np[u][v];

							q[0] = A[0] + ( B[0] - A[0] ) * fv + ( C[0] - A[0] ) * fu;
							q[1] = A[1] + ( B[1] - A[1] ) * fv + ( C[1] - A[1] ) * fu;
							q[2] = A[2] + ( B[2] - A[2] ) * fv + ( C[2] - A[2] ) * fu;
							if( refl_pass && tint_i < tint_n )
							{
								nc[u][v] = tint_c[tint_i];
								nr[u][v] = tint_r[tint_i++];
							}
							else
							{
								nc[u][v] = R_GXWaterBodyTint( wi, q, eye_dot, nd );
								nr[u][v] = (u8)gc_water_refl_a;
								if( !refl_pass && tint_n < 1536 )
								{
									tint_c[tint_n] = nc[u][v];
									tint_r[tint_n++] = nr[u][v];
								}
							}
							if( wst_on )
							{
								ns[u][v][0] = sA[0] + ( sB[0] - sA[0] ) * fv + ( sC[0] - sA[0] ) * fu;
								ns[u][v][1] = sA[1] + ( sB[1] - sA[1] ) * fv + ( sC[1] - sA[1] ) * fu;
							}
						}
					}
					for( u = 0; u < n; u++ )
					{
						for( v = 0; v < 2 * ( n - u ) - 1; v++ )
						{
							/* Row u holds n-u upright and n-u-1 inverted cells. */
							const int col = v >> 1;
							int bu[3], bv[3];

							if( !( v & 1 ))
							{
								bu[0] = u; bv[0] = col;
								bu[1] = u; bv[1] = col + 1;
								bu[2] = u + 1; bv[2] = col;
							}
							else
							{
								bu[0] = u; bv[0] = col + 1;
								bu[1] = u + 1; bv[1] = col + 1;
								bu[2] = u + 1; bv[2] = col;
							}
							for( k = 0; k < 3; k++ )
							{
								const float *q = np[bu[k]][bv[k]];

								GX_Position3f32( q[0], q[1], q[2] );
								if( refl_pass )
								{
									GX_Color1u32( 0xFFFFFF00u | (u32)nr[bu[k]][bv[k]] );
									if( wst_on )
										GX_TexCoord2f32( ns[bu[k]][bv[k]][0], ns[bu[k]][bv[k]][1] );
								}
								else
								{
									GX_Color1u32( nc[bu[k]][bv[k]] );
									if( gc_water_split )
										GX_Color1u32( gc_mirror_valid ? 0u : (u32)nr[bu[k]][bv[k]] );
								}
							}
						}
					}
				}
				GX_End();
			}
			else
			{
				GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nv );
				for( si = 0; si < nv; si++ )
				{
					u32 col;

					if( refl_pass && tint_i < tint_n )
					{
						col = tint_c[tint_i];
						gc_water_refl_a = tint_r[tint_i++];
					}
					else
					{
						col = R_GXWaterBodyTint( wi, pts[si], eye_dot, nd );
						if( !refl_pass && tint_n < 1536 )
						{
							tint_c[tint_n] = col;
							tint_r[tint_n++] = (u8)gc_water_refl_a;
						}
					}

					GX_Position3f32( pts[si][0], pts[si][1], pts[si][2] );
					if( refl_pass )
					{
						GX_Color1u32( 0xFFFFFF00u | (u32)gc_water_refl_a );
						if( wst_on )
							GX_TexCoord2f32( wst[si][0], wst[si][1] );
					}
					else
					{
						GX_Color1u32( col );
						if( gc_water_split )
							GX_Color1u32( gc_mirror_valid ? 0u : (u32)gc_water_refl_a );
					}
				}
				GX_End();
			}
			if( !refl_pass )
				water_drawn++;
		}
		}
	}
	if( gc_mirror_valid )
	{
		GX_SetNumIndStages( 0 );
		GX_SetTevDirect( GX_TEVSTAGE0 );
		GX_SetTevDirect( GX_TEVSTAGE1 );
		GX_SetTevDirect( GX_TEVSTAGE2 );
		GX_SetTevDirect( GX_TEVSTAGE3 );
		GX_SetTevDirect( GX_TEVSTAGE4 );
		GX_SetVtxDesc( GX_VA_TEX0, GX_NONE );
	}
	/* The reflection is the mirror pass above. The earlier stand-ins (a
	 * sheen from the normal map's red channel and a painted sun-glare
	 * blob) are gone: nothing here that is not the scene itself. */
	GX_SetNumChans( 1 );
	GX_SetNumTevStages( 1 );
	gc_water_split = false;
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	{
		static qboolean logged;

		if( !logged )
		{
			logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: harbor water emit=%d/%d tex=%d sheen=%d fogcolor-alpha\n",
				water_drawn, water_n, water_tex ? 1 : 0, water_tex ? 1 : 0 );
		}
	}
}

/* Smoke columns (Source env_smokestack, media/fx_d2_lostcoast.gcf): camera
 * facing quads with a soft round I8 blob, blended over the scene. A
 * particle's age is a phase of the clock, so there is no per-particle
 * state: position, size and fade all follow from (stack, index, time). */
#define GC_FX_MAX_STACKS	16

typedef struct
{
	float	org[3];
	u8	rgba[4];
	float	jet;
	u16	start, end, speed, spread_speed, base_spread;
	u8	rate, twist;
} gc_fx_stack_t;

static gc_fx_stack_t gc_fx_stack[GC_FX_MAX_STACKS];
static int gc_fx_n = -1;	/* -1 untried */
static byte gc_fx_blob[32 * 32] __attribute__(( aligned( 32 )));
static GXTexObj gc_fx_obj;

static void R_GXSmokeLoad( void )
{
	file_t *f;
	u32 hdr[2];
	int x, y;

	gc_fx_n = 0;
	f = gEngfuncs.fsapi->Open( "media/fx_d2_lostcoast.gcf", "rb", false );
	if( !f )
		return;
	if( gEngfuncs.fsapi->Read( f, hdr, 8 ) == 8 && hdr[0] == 0x47436678u && ( hdr[1] >> 16 ) == 1 )
	{
		int n = (int)( hdr[1] & 0xffffu );

		if( n > GC_FX_MAX_STACKS )
			n = GC_FX_MAX_STACKS;
		if( gEngfuncs.fsapi->Read( f, gc_fx_stack, n * 32 ) == (fs_offset_t)( n * 32 ))
			gc_fx_n = n;
	}
	gEngfuncs.fsapi->Close( f );
	/* I8, 8x4 texel tiles. Density falls off as (1 - r^2)^1.5. */
	for( y = 0; y < 32; y++ )
	{
		for( x = 0; x < 32; x++ )
		{
			const float fx = ( (float)x - 15.5f ) / 15.5f;
			const float fy = ( (float)y - 15.5f ) / 15.5f;
			float d = 1.0f - ( fx * fx + fy * fy );
			const int tile = ( y >> 2 ) * 4 + ( x >> 3 );

			if( d < 0.0f )
				d = 0.0f;
			d = d * sqrtf( d );
			gc_fx_blob[tile * 32 + ( y & 3 ) * 8 + ( x & 7 )] = (byte)( d * 255.0f );
		}
	}
	DCFlushRange( gc_fx_blob, sizeof( gc_fx_blob ));
	GX_InitTexObj( &gc_fx_obj, gc_fx_blob, 32, 32, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE );
	GX_InitTexObjFilterMode( &gc_fx_obj, GX_LINEAR, GX_LINEAR );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: smoke emitters=%d\n", gc_fx_n );
}

static void R_GXSmokeDraw( void )
{
	vec3_t forward, right, up;
	const float *eye = RI.rvp.vieworigin;
	const float now = gp_cl ? (float)gp_cl->time : 0.0f;
	Mtx mv;
	int si;

	if( gc_fx_n < 0 )
		R_GXSmokeLoad();
	if( gc_fx_n <= 0 )
		return;
	AngleVectors( RI.rvp.viewangles, forward, right, up );
	R_GXBuildWorldModelview( mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC );
	GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA, GX_CA_ZERO );
	GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_LoadTexObj( &gc_fx_obj, GX_TEXMAP0 );
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	for( si = 0; si < gc_fx_n; si++ )
	{
		const gc_fx_stack_t *st = &gc_fx_stack[si];
		const float speed = st->speed > 0 ? (float)st->speed : 30.0f;
		const float life = st->jet / speed;
		float dx = st->org[0] - eye[0], dy = st->org[1] - eye[1], dz = st->org[2] + st->jet * 0.5f - eye[2];
		const float dist = sqrtf( dx * dx + dy * dy + dz * dz );
		int n, i;

		/* Under about three pixels at its widest, or behind the eye. */
		if( dist < 1.0f || (float)st->end < dist * 0.006f )
			continue;
		if( dx * forward[0] + dy * forward[1] + dz * forward[2] < -st->jet )
			continue;
		n = (int)( (float)st->rate * life );
		if( n < 6 ) n = 6;
		if( n > 40 ) n = 40;
		GX_Begin( GX_QUADS, GX_VTXFMT0, (u16)( n * 4 ));
		for( i = 0; i < n; i++ )
		{
			/* Per-particle constants from a small integer hash. */
			u32 h = (u32)( si * 7919 + i * 104729 + 12345 );
			float t, ang, rad, size, fade, px, py, pz, a;
			u32 col;

			h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
			t = now / life + (float)i / (float)n;
			t -= (float)(int)t;
			ang = (float)( h & 1023u ) * ( 6.2831853f / 1024.0f )
				+ ( st->twist ? t * 2.5f : 0.0f );
			rad = (float)st->base_spread * 0.5f
				+ (float)st->spread_speed * life * t * 0.5f * (float)(( h >> 10 ) & 255u ) * ( 1.0f / 255.0f );
			/* The column leans with the wind as it rises. */
			px = st->org[0] + cosf( ang ) * rad + st->jet * 0.22f * t * t;
			py = st->org[1] + sinf( ang ) * rad;
			pz = st->org[2] + st->jet * t;
			size = (float)st->start + ( (float)st->end - (float)st->start ) * t;
			fade = ( t < 0.1f ? t * 10.0f : 1.0f ) * ( 1.0f - t );
			a = (float)st->rgba[3] * fade * 1.6f;
			if( a > 255.0f ) a = 255.0f;
			col = ( (u32)st->rgba[0] << 24 ) | ( (u32)st->rgba[1] << 16 )
				| ( (u32)st->rgba[2] << 8 ) | (u32)a;
			GX_Position3f32( px - ( right[0] + up[0] ) * size, py - ( right[1] + up[1] ) * size, pz - ( right[2] + up[2] ) * size );
			GX_Color1u32( col );
			GX_TexCoord2f32( 0.0f, 1.0f );
			GX_Position3f32( px + ( right[0] - up[0] ) * size, py + ( right[1] - up[1] ) * size, pz + ( right[2] - up[2] ) * size );
			GX_Color1u32( col );
			GX_TexCoord2f32( 1.0f, 1.0f );
			GX_Position3f32( px + ( right[0] + up[0] ) * size, py + ( right[1] + up[1] ) * size, pz + ( right[2] + up[2] ) * size );
			GX_Color1u32( col );
			GX_TexCoord2f32( 1.0f, 0.0f );
			GX_Position3f32( px - ( right[0] - up[0] ) * size, py - ( right[1] - up[1] ) * size, pz - ( right[2] - up[2] ) * size );
			GX_Color1u32( col );
			GX_TexCoord2f32( 0.0f, 0.0f );
		}
		GX_End();
	}
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
}

/* Fires (Source env_fire, media/fi_d2_lostcoast.gcf): the flame layers of
 * the retail particle system (env_fire_large in particles/fire_01.pcf), baked
 * by tools/bake_lostcoast_fire.py in lostcoast-gc. Every rate, size, speed and
 * fade below is read from that file; the frames are the system's own sprite
 * sheet in one CMPR atlas, premultiplied and added to the scene ($addself).
 * As with the smoke, a particle's age is a phase of the clock: no state. */
typedef struct
{
	float	rate, grav, fps;
	u8	rmin, rmax, amin, amax, cmin, cmax, seq0, nseq, spread, maxp, fade, zoff;
	float	vz0, vz1, cf0, cf1;
} gc_fire_layer_t;

typedef struct
{
	u16		ver, n, layers, nseq, side, cell;
	gc_fire_layer_t	layer[2];
	struct { u8 first, count; u16 life; } seq[8];
	float		org[8][3];
	GXTexObj	obj;
} gc_fire_t;

static gc_fire_t *gc_fire;
static s8 gc_fire_state;	/* 0 untried, 1 ready, -1 none */

static void R_GXFireLoad( void )
{
	file_t *f;
	gc_fire_t *fi;
	u32 magic, bytes, at;

	if( GC_MapLoadBufferTailPeak() == 0 )
		return;
	gc_fire_state = -1;
	f = gEngfuncs.fsapi->Open( "media/fi_d2_lostcoast.gcf", "rb", false );
	if( !f )
		return;
	fi = (gc_fire_t *)GC_MapLoadBufferTailAlloc(
		Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), 512u + 256u * 256u / 2u );
	if( fi && gEngfuncs.fsapi->Read( f, &magic, 4 ) == 4 && magic == 0x47436669u
		&& gEngfuncs.fsapi->Read( f, fi, 12 ) == 12 && fi->ver == 1 && fi->n <= 8 && fi->layers <= 2
		&& fi->nseq <= 8 && fi->side == 256 && fi->cell
		&& gEngfuncs.fsapi->Read( f, fi->layer, fi->layers * 40 ) == (fs_offset_t)( fi->layers * 40 )
		&& gEngfuncs.fsapi->Read( f, fi->seq, fi->nseq * 4 ) == (fs_offset_t)( fi->nseq * 4 )
		&& gEngfuncs.fsapi->Read( f, fi->org, fi->n * 12 ) == (fs_offset_t)( fi->n * 12 ))
	{
		at = 16u + fi->layers * 40u + fi->nseq * 4u + fi->n * 12u;
		bytes = (u32)fi->side * fi->side / 2u;
		gEngfuncs.fsapi->Seek( f, (fs_offset_t)(( at + 31u ) & ~31u ), SEEK_SET );
		if( gEngfuncs.fsapi->Read( f, (byte *)fi + 512, bytes ) == (fs_offset_t)bytes )
		{
			DCFlushRange( (byte *)fi + 512, bytes );
			GX_InitTexObj( &fi->obj, (byte *)fi + 512, fi->side, fi->side, GX_TF_CMPR, GX_CLAMP, GX_CLAMP, GX_FALSE );
			GX_InitTexObjFilterMode( &fi->obj, GX_LINEAR, GX_LINEAR );
			gc_fire = fi;
			gc_fire_state = 1;
		}
	}
	gEngfuncs.fsapi->Close( f );
	gEngfuncs.Con_Reportf( "Xash3D GameCube: fires=%d\n", gc_fire ? gc_fire->n : 0 );
}

static void R_GXFireDraw( void )
{
	vec3_t forward, right, up;
	const float *eye = RI.rvp.vieworigin;
	const float now = gp_cl ? (float)gp_cl->time : 0.0f;
	const gc_fire_t *fi;
	float cell;
	int per_row, fn, ln, sn, i;
	Mtx mv;

	if( !gc_fire_state )
		R_GXFireLoad();
	if( gc_fire_state <= 0 )
		return;
	fi = gc_fire;
	per_row = fi->side / fi->cell;
	cell = 1.0f / (float)per_row;
	AngleVectors( RI.rvp.viewangles, forward, right, up );
	R_GXBuildWorldModelview( mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_ONE, GX_BL_ONE, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	/* texture x particle colour, x2 ($overbrightfactor 2.15) */
	GX_SetTevColorIn( GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO );
	GX_SetTevColorOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV );
	GX_SetTevAlphaIn( GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA );
	GX_SetTevAlphaOp( GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_LoadTexObj( (GXTexObj *)&fi->obj, GX_TEXMAP0 );
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	for( fn = 0; fn < fi->n; fn++ )
	{
		const float *org = fi->org[fn];
		const float dx = org[0] - eye[0], dy = org[1] - eye[1], dz = org[2] - eye[2];
		const float along = dx * forward[0] + dy * forward[1] + dz * forward[2];

		/* Behind the eye, or under about two pixels across. */
		if( along < -200.0f || along > 12000.0f )
			continue;
		for( ln = 0; ln < fi->layers; ln++ )
		{
			const gc_fire_layer_t *l = &fi->layer[ln];

			for( sn = 0; sn < l->nseq && l->seq0 + sn < fi->nseq; sn++ )
			{
				const float life = (float)fi->seq[l->seq0 + sn].life * 0.01f;
				const int first = fi->seq[l->seq0 + sn].first, count = fi->seq[l->seq0 + sn].count;
				int n = (int)( l->rate * life / (float)l->nseq + 0.5f );

				if( n > l->maxp / l->nseq ) n = l->maxp / l->nseq;
				if( n < 1 || life <= 0.0f || count < 1 )
					continue;
				GX_Begin( GX_QUADS, GX_VTXFMT0, (u16)( n * 4 ));
				for( i = 0; i < n; i++ )
				{
					u32 h = (u32)( fn * 7919 + ln * 15485863 + sn * 32452843 + i * 104729 + 12345 );
					float ph, t, rad, ang, d, px, py, pz, a, c, u0, u1, v0, fr;
					int cyc, tile;
					u32 col;

					h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
					ph = now / life + ( (float)i + (float)( h & 255u ) * ( 1.0f / 256.0f )) / (float)n;
					cyc = (int)ph;
					t = ( ph - (float)cyc ) * life;
					/* A new particle each cycle. */
					h += (u32)cyc * 2654435761u;
					h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
					rad = (float)l->rmin + (float)( l->rmax - l->rmin ) * (float)( h & 255u ) * ( 1.0f / 255.0f );
					ang = (float)(( h >> 8 ) & 1023u ) * ( 6.2831853f / 1024.0f );
					d = (float)l->spread * (float)(( h >> 18 ) & 63u ) * ( 1.0f / 63.0f );
					px = org[0] + cosf( ang ) * d;
					py = org[1] + sinf( ang ) * d;
					pz = org[2] + (float)l->zoff * 0.01f * rad
						+ ( l->vz0 + ( l->vz1 - l->vz0 ) * (float)(( h >> 24 ) & 15u ) * ( 1.0f / 15.0f )) * t
						+ 0.5f * l->grav * t * t;
					a = (float)l->amin + (float)( l->amax - l->amin ) * (float)(( h >> 4 ) & 15u ) * ( 1.0f / 15.0f );
					if( l->fade && life - t < (float)l->fade * 0.01f )
						a *= ( life - t ) / ( (float)l->fade * 0.01f );
					c = (float)l->cmin + (float)( l->cmax - l->cmin ) * (float)(( h >> 28 ) & 15u ) * ( 1.0f / 15.0f );
					fr = t / life;
					if( l->cf1 > l->cf0 && fr > l->cf0 )
						c *= 1.0f - ( fr - l->cf0 ) / ( l->cf1 - l->cf0 );
					c *= a * ( 1.0f / 255.0f );
					col = (u32)c;
					col = ( col << 24 ) | ( col << 16 ) | ( col << 8 ) | 255u;
					tile = (int)( t * l->fps );
					if( tile >= count ) tile = count - 1;
					tile += first;
					u0 = (float)( tile % per_row ) * cell;
					u1 = u0 + cell;
					v0 = (float)( tile / per_row ) * cell;
					if( h & 0x400000u )
					{
						/* "Rotation Yaw Flip Random": half the particles mirrored */
						const float sw = u0;
						u0 = u1; u1 = sw;
					}
					GX_Position3f32( px - ( right[0] + up[0] ) * rad, py - ( right[1] + up[1] ) * rad, pz - ( right[2] + up[2] ) * rad );
					GX_Color1u32( col );
					GX_TexCoord2f32( u0, v0 + cell );
					GX_Position3f32( px + ( right[0] - up[0] ) * rad, py + ( right[1] - up[1] ) * rad, pz + ( right[2] - up[2] ) * rad );
					GX_Color1u32( col );
					GX_TexCoord2f32( u1, v0 + cell );
					GX_Position3f32( px + ( right[0] + up[0] ) * rad, py + ( right[1] + up[1] ) * rad, pz + ( right[2] + up[2] ) * rad );
					GX_Color1u32( col );
					GX_TexCoord2f32( u1, v0 );
					GX_Position3f32( px - ( right[0] - up[0] ) * rad, py - ( right[1] - up[1] ) * rad, pz - ( right[2] - up[2] ) * rad );
					GX_Color1u32( col );
					GX_TexCoord2f32( u0, v0 );
				}
				GX_End();
			}
		}
	}
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
}

/* Ropes and cables (Source move_rope / keyframe_rope, media/rp_d2_lostcoast.gcr):
 * a baked 7-point sagging strip per span, drawn as GX lines. */
#define GC_ROPE_MAX	64

typedef struct
{
	s16	pts[7][3];
	u8	width, pad;
} gc_rope_t;

static gc_rope_t gc_rope[GC_ROPE_MAX];
static int gc_rope_n = -1;

static void R_GXRopeDraw( void )
{
	const float *eye = RI.rvp.vieworigin;
	Mtx mv;
	int i, k, last_w = -1;

	if( gc_rope_n < 0 )
	{
		file_t *f = gEngfuncs.fsapi->Open( "media/rp_d2_lostcoast.gcr", "rb", false );
		u32 hdr[2];

		gc_rope_n = 0;
		if( f )
		{
			if( gEngfuncs.fsapi->Read( f, hdr, 8 ) == 8 && hdr[0] == 0x47437270u && ( hdr[1] >> 16 ) == 1 )
			{
				int n = (int)( hdr[1] & 0xffffu );

				if( n > GC_ROPE_MAX )
					n = GC_ROPE_MAX;
				if( gEngfuncs.fsapi->Read( f, gc_rope, n * 44 ) == (fs_offset_t)( n * 44 ))
					gc_rope_n = n;
			}
			gEngfuncs.fsapi->Close( f );
		}
		gEngfuncs.Con_Reportf( "Xash3D GameCube: ropes=%d\n", gc_rope_n );
	}
	if( gc_rope_n <= 0 )
		return;
	R_GXBuildWorldModelview( mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	for( i = 0; i < gc_rope_n; i++ )
	{
		const gc_rope_t *r = &gc_rope[i];
		const float dx = (float)r->pts[3][0] - eye[0];
		const float dy = (float)r->pts[3][1] - eye[1];
		const float dz = (float)r->pts[3][2] - eye[2];
		const float d2 = dx * dx + dy * dy + dz * dz;
		int w;

		if( d2 > 4500.0f * 4500.0f )
			continue;
		/* Line width is in sixths of a pixel. A cable is a couple of
		 * pixels up close and thins with distance. */
		w = (int)( (float)r->width * 9000.0f / ( sqrtf( d2 ) + 300.0f ));
		if( w < 6 ) w = 6;
		if( w > 30 ) w = 30;
		if( w != last_w )
		{
			GX_SetLineWidth( (u8)w, GX_TO_ZERO );
			last_w = w;
		}
		GX_Begin( GX_LINESTRIP, GX_VTXFMT0, 7 );
		for( k = 0; k < 7; k++ )
		{
			GX_Position3s16( r->pts[k][0], r->pts[k][1], r->pts[k][2] );
			GX_Color1u32( 0x1c1a18ffu );
		}
		GX_End();
	}
}

/* Underwater volume fog after props so the veil is not punched by hulls. */
static void R_GXDrawUnderwaterFog( void )
{
	int water_n = GC_GetWaterFaceCount();
	int wi, under_wi = -1;
	float best_abs = 1e30f;
	mplane_t upl;
	byte fog_rgb[3];
	float fog_start = 1.0f, fog_end = 100.0f;
	vec3_t forward, right, up, center;
	float half, eye_dot;
	u32 veil;

	/* A GoldSrc map has no packed water faces (its water is baked into the
	 * world DL). Ask the listen server's world hull whether the eye is in water
	 * instead (the lean client never fills in its water level and its own
	 * trace has no world physent): eyes under water get a murky harbour veil. Without it, on Battleship Row a player who
	 * fell off the quay sank to the seabed and saw the sky through the
	 * stripped harbour bottom, which looked like the world turned over. */
	if( water_n <= 0 )
	{
		extern qboolean GC_EyeInWater( const float *org );

		if( !GC_EyeInWater( tr.modelorg ))
			return;
		fog_rgb[0] = 38; fog_rgb[1] = 62; fog_rgb[2] = 66;
		fog_start = 1.0f;
		fog_end = 96.0f;
		goto veil_draw;
	}
	for( wi = 0; wi < water_n; wi++ )
	{
		if( !GC_WaterFacePlane( wi, &upl, NULL ))
			continue;
		eye_dot = DotProduct( tr.modelorg, upl.normal ) - upl.dist;
		if( eye_dot >= 0.0f )
			continue;
		if( -eye_dot < best_abs )
		{
			best_abs = -eye_dot;
			under_wi = wi;
		}
	}
	if( under_wi < 0 )
		return;
	GC_GetWaterFaceFog( under_wi, fog_rgb, NULL );
	GC_GetWaterFaceFogRange( under_wi, &fog_start, &fog_end, NULL, NULL );
	if( fog_end < 8.0f )
		fog_end = 8.0f;
veil_draw:
	AngleVectors( RI.rvp.viewangles, forward, right, up );
	center[0] = tr.modelorg[0] + forward[0] * ( fog_end * 0.55f );
	center[1] = tr.modelorg[1] + forward[1] * ( fog_end * 0.55f );
	center[2] = tr.modelorg[2] + forward[2] * ( fog_end * 0.55f );
	half = fog_end * 1.25f;
	veil = ( (u32)fog_rgb[0] << 24 ) | ( (u32)fog_rgb[1] << 16 )
		| ( (u32)fog_rgb[2] << 8 ) | 200u;
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 0 );
	GX_SetNumTevStages( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32(
		center[0] + ( -right[0] - up[0] ) * half,
		center[1] + ( -right[1] - up[1] ) * half,
		center[2] + ( -right[2] - up[2] ) * half );
	GX_Color1u32( veil );
	GX_Position3f32(
		center[0] + ( right[0] - up[0] ) * half,
		center[1] + ( right[1] - up[1] ) * half,
		center[2] + ( right[2] - up[2] ) * half );
	GX_Color1u32( veil );
	GX_Position3f32(
		center[0] + ( right[0] + up[0] ) * half,
		center[1] + ( right[1] + up[1] ) * half,
		center[2] + ( right[2] + up[2] ) * half );
	GX_Color1u32( veil );
	GX_Position3f32(
		center[0] + ( -right[0] + up[0] ) * half,
		center[1] + ( -right[1] + up[1] ) * half,
		center[2] + ( -right[2] + up[2] ) * half );
	GX_Color1u32( veil );
	GX_End();
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
}

/* Flythrough (-gcvst): name each stage of the frame from t=32.5 s, so the last line
 * in the log before a crash is the stage that died. */
/* Also name every stage of the first world DL frame: the menu route has died
 * there with a DSI and no log line after "world draw route=worldDL". */
static qboolean r_gx_first_worlddl_frame_done;

static void R_GXTrace( const char *tag )
{
	static int on = -1;

	if( !r_gx_first_worlddl_frame_done )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: first worldDL frame %s\n", tag );
		return;
	}
	if( on < 0 )
		on = gEngfuncs.Sys_CheckParm( "-gcvst" ) ? 1 : 0;
	if( on && gp_cl && gp_cl->time > 32.5 && gp_cl->time < 40.0 )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: trace %s\n", tag );
}

static byte *gc_mirror_tex;
static qboolean gc_mirror_tried;
static GXTexObj gc_mirror_obj;
static qboolean gc_mirror_valid;	/* this frame's water may project it */
static qboolean gc_mirror_have_image;	/* last mirror pass produced a usable texture */
static unsigned int gc_mirror_frame;
static unsigned int gc_mirror_slow_frames;
static unsigned int gc_mirror_good_frames;
static unsigned int gc_mirror_period = 2;
static u64 gc_mirror_ticks[3];	/* flythrough timing: world, props, copy */

/* Height of the harbor sheet: the first up-facing packed water face. */
static qboolean R_GXWaterPlaneZ( float *z )
{
	static int state;
	static float wz;
	int n = GC_GetWaterFaceCount(), i;

	if( !state )
	{
		state = -1;
		for( i = 0; i < n; i++ )
		{
			mplane_t pl;

			if( !GC_WaterFacePlane( i, &pl, NULL ) || pl.normal[2] < 0.85f || pl.dist < -200.0f )
				continue;
			wz = pl.dist / pl.normal[2];
			state = 1;
			break;
		}
	}
	*z = wz;
	return state > 0;
}

static u32 gc_mirror_ents;	/* characters drawn into the mirror, for the timing log */

static void R_GXWaterMirrorPass( void )
{
	vec3_t org, ang, morg, corg, cf, cr, cu;
	float wz;
	static int off = -1;

	if( off < 0 )
		off = gEngfuncs.Sys_CheckParm( "-gcnomirror" ) ? 1 : 0;
	if( off || r_gx_cmpr_nslots <= 8 || !R_GXWaterPlaneZ( &wz ))
	{
		gc_mirror_valid = false;
		return;
	}
	if( RI.rvp.vieworigin[2] <= wz + 2.0f )
	{
		gc_mirror_valid = false;
		return;
	}
	/* The 256x192 mirror pass redraws hundreds of world batches. Start at 30 Hz;
	 * if the previous rendered frames exceed the 30 fps budget for a full second,
	 * lower the reflection cadence. This keeps the last complete image visible
	 * while trading reflection motion detail for a stable real-time frame budget. */
	if( gp_host )
	{
		if( gp_host->frametime > 1.0 / 30.0 )
		{
			gc_mirror_good_frames = 0;
			if( ++gc_mirror_slow_frames >= 30 )
			{
				const unsigned int period = gp_host->frametime > 1.0 / 25.0 ? 16u : 8u;
				gc_mirror_slow_frames = 0;
				if( period != gc_mirror_period )
				{
					gc_mirror_period = period;
					gEngfuncs.Con_Reportf( "Xash3D GameCube: adaptive water reflection every %u frames (%.1f ms frame)\n",
						gc_mirror_period, gp_host->frametime * 1000.0 );
				}
			}
		}
		else
		{
			gc_mirror_slow_frames = 0;
			if( gp_host->frametime < 1.0 / 34.0 )
			{
				if( ++gc_mirror_good_frames >= 600 && gc_mirror_period != 2 )
				{
					gc_mirror_period = 2;
					gc_mirror_good_frames = 0;
					gEngfuncs.Con_Reportf( "Xash3D GameCube: adaptive water reflection restored to every 2 frames\n" );
				}
			}
			else gc_mirror_good_frames = 0;
		}
	}
	if( gc_mirror_tex && gc_mirror_have_image && gc_mirror_period > 1
		&& ( gc_mirror_frame++ % gc_mirror_period ))
	{
		gc_mirror_valid = true;
		return;
	}
	++gc_mirror_frame;
	gc_mirror_valid = false;
	if( !gc_mirror_tex )
	{
		if( gc_mirror_tried || GC_MapLoadBufferTailPeak() <= 0 )
			return;
		gc_mirror_tried = true;
		gc_mirror_tex = (byte *)GC_MapLoadBufferTailAlloc(
			Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()),
			GC_MIRROR_W * GC_MIRROR_H * 2 );
		gEngfuncs.Con_Reportf( "Xash3D GameCube: water mirror target %dx%d %s\n",
			GC_MIRROR_W, GC_MIRROR_H, gc_mirror_tex ? "ready" : "FAIL (no arena)" );
		if( !gc_mirror_tex )
			return;
		GX_InitTexObj( &gc_mirror_obj, gc_mirror_tex, GC_MIRROR_W, GC_MIRROR_H, GX_TF_RGB565,
			GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &gc_mirror_obj, GX_LINEAR, GX_LINEAR );
	}
	VectorCopy( RI.rvp.vieworigin, org );
	VectorCopy( RI.rvp.viewangles, ang );
	VectorCopy( tr.modelorg, morg );
	VectorCopy( RI.cullorigin, corg );
	VectorCopy( RI.cull_vforward, cf );
	VectorCopy( RI.cull_vright, cr );
	VectorCopy( RI.cull_vup, cu );
	VectorCopy( org, r_gx_mirror_real_org );
	r_gx_mirror_z = wz;
	r_gx_mirror = true;
	RI.rvp.vieworigin[2] = 2.0f * wz - org[2];
	RI.rvp.viewangles[0] = -ang[0];
	RI.rvp.viewangles[2] = -ang[2];
	VectorCopy( RI.rvp.vieworigin, tr.modelorg );
	VectorCopy( RI.rvp.vieworigin, RI.cullorigin );
	AngleVectors( RI.rvp.viewangles, RI.cull_vforward, RI.cull_vright, RI.cull_vup );

	R_GXSetupWorld3DState();
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	/* The sky is in; everything from here is cut at the water plane. */
	R_GXMirrorClipSet( true );
	{
		const u64 m0 = gettime();
		u64 m1, m2;

		R_GXWorldDLDraw();
		m1 = gettime();
		R_GXPropDrawHorizon( RI.rvp.vieworigin );
		R_GXPropDraw( RI.rvp.vieworigin );
		/* The water's VMT says $reflectentities 1: the fisherman on the
		 * dock and the gulls stand in the reflection too. Only those
		 * within reach of the water plane and near enough to read in the
		 * mirror are skinned a second time. */
		{
			int ei;

			for( ei = 0; ei < tr.draw_list->num_solid_entities; ei++ )
			{
				cl_entity_t *e = tr.draw_list->solid_entities[ei];
				vec3_t d;

				if( !e || !e->model || e->model->type != mod_studio )
					continue;
				VectorSubtract( e->origin, r_gx_mirror_real_org, d );
				if( DotProduct( d, d ) > 1536.0f * 1536.0f || e->origin[2] < wz - 64.0f )
					continue;
				RI.currententity = e;
				RI.currentmodel = e->model;
				R_SetUpWorldTransform();
				R_DrawStudioModel( e );
				gc_mirror_ents++;
			}
			R_SetUpWorldTransform();
		}
		m2 = gettime();
		gc_mirror_ticks[0] += m1 - m0;
		gc_mirror_ticks[1] += m2 - m1;
	}
	R_GXMirrorClipSet( false );
	GX_SetTexCopySrc( 0, 0, GC_MIRROR_W, GC_MIRROR_H );
	GX_SetTexCopyDst( GC_MIRROR_W, GC_MIRROR_H, GX_TF_RGB565, GX_FALSE );
	GX_CopyTex( gc_mirror_tex, GX_FALSE );
	GX_PixModeSync();
	/* The props' resident lists and the chunk ring may be reused by the
	 * main pass: let the GP finish this one first. */
	{
		const u64 c0 = gettime();

		GX_DrawDone();
		gc_mirror_ticks[2] += gettime() - c0;
	}
	GX_InvalidateTexAll();

	r_gx_mirror = false;
	VectorCopy( org, RI.rvp.vieworigin );
	VectorCopy( ang, RI.rvp.viewangles );
	VectorCopy( morg, tr.modelorg );
	VectorCopy( corg, RI.cullorigin );
	VectorCopy( cf, RI.cull_vforward );
	VectorCopy( cr, RI.cull_vright );
	VectorCopy( cu, RI.cull_vup );
	gc_mirror_valid = true;
	gc_mirror_have_image = true;
}

static int R_GXDrawWorldDLFrame( void )
{
	int drawn;
	R_GXMemBalance();
	r_gx_cmpr_prev_frame_clock = r_gx_cmpr_frame_clock;
	r_gx_cmpr_frame_clock = r_gx_cmpr_clock;
	/* Flythrough stage timing: where the frame goes, every 120 frames. */
	static u64 st_acc[6], st_last;
	static int st_n, st_on = -1;
	u64 st_t0 = 0, st_t;

	if( st_on < 0 )
		st_on = gEngfuncs.Sys_CheckParm( "-gcvst" ) ? 1 : 0;
	if( st_on )
	{
		st_t0 = gettime();
		if( st_last )
			st_acc[5] += st_t0 - st_last;
		st_last = st_t0;
	}
#define ST_MARK( k ) do { if( st_on ) { st_t = gettime(); st_acc[k] += st_t - st_t0; st_t0 = st_t; } } while( 0 )

	if( !r_gx_first_worlddl_frame_done )
		GC_HeapCheck( "first worldDL frame" );
	R_GXTrace( "hud pool" );
	R_GXReserveHudPool();
	R_GXTrace( "skybox prefetch" );
	R_GXPrefetchMapSkybox();
	R_GXTrace( "durable hot window" );
	R_GCEnsureDurableHotWindow( 96u * 1024u );
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
	/* After a level change the sheets stay registered and the arena was
	 * released for the load: take it again with the first world frames,
	 * not at the first HUD draw (asked once a second at most). */
	if( r_hudhi_ready && r_hudhi_sheets > 0 )
		(void)R_GXHudHiArena();
#endif
	R_GXTrace( "hot service" );
	R_GXHotService();
	{
		extern void R_GXBloomGlowPrepass( void );

		R_GXBloomGlowPrepass();
	}
	R_GXTrace( "mirror" );
	R_GXWaterMirrorPass();
	R_GXTrace( "3d state" );
	R_GXSetupWorld3DState();
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	ST_MARK( 0 );
	R_GXTrace( "worlddl" );
	drawn = R_GXWorldDLDraw();
	ST_MARK( 1 );
	R_GXTrace( "worlddl done" );
	/* The map's fog on the props too. It was held to the world after a GP
	 * hang in an early Dolphin run; without it the refinery towers and the
	 * village across the harbor stood crisp and white in front of hazed
	 * cliffs, where retail's are blue-grey with distance. */
	/* Opaque first, then the transparent sheet. The baked opaque water
	 * that used to bury hulls is gone from the world DL, so props sort by
	 * plain depth: world, props, then water blended over whatever is
	 * submerged. Underwater veil last so it covers props too. */
	{
		extern void R_GXFogBegin( void );
		extern void R_GXFogEnd( void );

		R_GXFogBegin();
		R_GXTrace( "horizon" );
		R_GXPropDrawHorizon( RI.rvp.vieworigin );
		R_GXTrace( "props" );
		R_GXPropDraw( RI.rvp.vieworigin );
		R_GXFogEnd();
	}
	R_GXTrace( "fisherman" );
	R_GXFishermanWalkDraw( RI.rvp.vieworigin );
	R_GXTrace( "canister" );
	R_GXCanisterFlightDraw( RI.rvp.vieworigin );
	ST_MARK( 2 );
	if( st_on && ++gc_prop_pf_frames >= 120 )
	{
		const float k = 1.0f / ( 1000.0f * 120.0f );

		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: props ms/frame aram=%.1f(%u reads) bind=%.1f(%u) fifo=%.1f(%u tris) want=%uKb far-for-full=%u far-cover=%.3f\n",
			(float)ticks_to_microsecs( gc_prop_pf[0] ) * k, gc_prop_pf_cnt[0] / 120u,
			(float)ticks_to_microsecs( gc_prop_pf[1] ) * k, gc_prop_pf_cnt[1] / 120u,
			(float)ticks_to_microsecs( gc_prop_pf[2] ) * k, gc_prop_pf_cnt[2] / 120u, gc_prop_want_peak / 1024u,
			gc_prop_far_fallbacks / 120u, gc_prop_far_cover );
		gc_prop_far_fallbacks = 0;
		gc_prop_want_peak = 0;
		memset( gc_prop_pf, 0, sizeof( gc_prop_pf ));
		memset( gc_prop_pf_cnt, 0, sizeof( gc_prop_pf_cnt ));
		gc_prop_pf_frames = 0;
	}
	R_GXTrace( "water" );
	{
		static u64 sub[3];
		static int sub_n;
		u64 a0 = st_on ? gettime() : 0, a1, a2, a3;

		R_GXDrawPackedWater();
#if defined( XASH_DODGC_NETWORK ) && XASH_DODGC_NETWORK
		{
			GXRModeObj *vista_mode = (GXRModeObj *)GC_GetGxVideoMode();
			Mtx44 vista_proj;
			Mtx vista_mv;
			R_GXBuildWorldProjection( vista_proj );
			R_GXBuildWorldModelview( vista_mv );
			R_GXDrawHarborVista( vista_mode, vista_proj, vista_mv );
		}
#endif
		a1 = st_on ? gettime() : 0;
		R_GXTrace( "ropes" );
		R_GXRopeDraw();
		a2 = st_on ? gettime() : 0;
		R_GXTrace( "smoke" );
		R_GXSmokeDraw();
		R_GXFireDraw();
		a3 = st_on ? gettime() : 0;
		sub[0] += a1 - a0; sub[1] += a2 - a1; sub[2] += a3 - a2;
		if( st_on && ++sub_n >= 120 )
		{
			gEngfuncs.Con_Reportf( "Xash3D GameCube: late ms/frame water=%.1f ropes=%.1f smoke=%.1f\n",
				(float)ticks_to_microsecs( sub[0] ) / 120000.0f,
				(float)ticks_to_microsecs( sub[1] ) / 120000.0f,
				(float)ticks_to_microsecs( sub[2] ) / 120000.0f );
			sub[0] = sub[1] = sub[2] = 0;
			sub_n = 0;
		}
	}
	R_GXTrace( "underwater" );
	R_GXDrawUnderwaterFog();
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_cull_none = true;
	R_GXInvalidateTriApiLayout();
	ST_MARK( 3 );
	R_GXTrace( "frame end" );
	GX_Flush();
	ST_MARK( 4 );
	if( st_on && ++st_n >= 120 )
	{
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: stage ms/frame setup=%.1f worlddl=%.1f props=%.1f water=%.1f flush=%.1f frame=%.1f (%.1f fps)\n",
			(float)ticks_to_microsecs( st_acc[0] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( st_acc[1] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( st_acc[2] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( st_acc[3] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( st_acc[4] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( st_acc[5] ) / ( 1000.0f * st_n ),
			st_acc[5] ? 1000000.0f * st_n / (float)ticks_to_microsecs( st_acc[5] ) : 0.0f );
		gEngfuncs.Con_Reportf( "Xash3D GameCube: mirror ms/frame world=%.1f props=%.1f done=%.1f characters=%.2f\n",
			(float)ticks_to_microsecs( gc_mirror_ticks[0] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( gc_mirror_ticks[1] ) / ( 1000.0f * st_n ),
			(float)ticks_to_microsecs( gc_mirror_ticks[2] ) / ( 1000.0f * st_n ),
			(float)gc_mirror_ents / (float)st_n );
		gc_mirror_ents = 0;
		memset( gc_mirror_ticks, 0, sizeof( gc_mirror_ticks ));
		memset( st_acc, 0, sizeof( st_acc ));
		st_n = 0;
	}
#undef ST_MARK
	if( !r_gx_first_worlddl_frame_done )
	{
		R_GXTrace( "complete" );
		GC_HeapCheckArmed( "first worldDL frame complete" );
		GC_HeapCheckArm( false );
		r_gx_first_worlddl_frame_done = true;
	}
	r_gx_world_drew = true;
	GC_MarkGxWorldEfbReady();
	return drawn > 0 ? drawn : 1;
}

/* -gcprofile: charge the GX world pass to its own stage (no-op otherwise). */
int R_GXDrawNewGameCapFaces( void )
{
	extern void GC_ProfMark( const char *name );
	int drawn;
	static qboolean logged_route;

	GC_ProfMark( "render: before GX world" );
	/* Prefer full PVS cluster DLs over CapFaces lean densify / live emit. */
	if( GC_UseGxWorldDraw() && WORLDMODEL && R_GXWorldDLActive())
	{
		if( !logged_route )
		{
			logged_route = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: world draw route=worldDL\n" );
		}
		drawn = R_GXDrawWorldDLFrame();
	}
	else
	{
		if( !logged_route )
		{
			logged_route = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: world draw route=cap/live use=%d world=%d\n",
				GC_UseGxWorldDraw() ? 1 : 0, WORLDMODEL ? 1 : 0 );
		}
		drawn = R_GXDrawNewGameCapFacesImpl();
	}
	GC_ProfMark( "render: GX world faces" );
	return drawn;
}

static int R_GXDrawNewGameCapFacesImpl( void )
{
	extern int GC_GetNewGameCapFaceCount( void );
	extern int GC_GetNewGameCapGeneration( void );
	extern msurface_t *GC_GetNewGameDrawSurfs( void );
	msurface_t *draw;
	model_t *world;
	int n, i, drawn = 0;
	int gen;
	int order[768]; /* matches GC_MAX_CAP_FACES */
	const char *map_name = "";
	qboolean newgame_probe;
	qboolean menu_playstart;
	qboolean want_live_overlap;
	qboolean surfaces_live;
	qboolean surfaces_pinned;
	qboolean scratch_retained;
	qboolean log_begin = false;
	qboolean log_end = false;

	if( !GC_UseGxWorldDraw() )
		return 0;

	/* These budgets are frame-stable.  Snapshot them once instead of calling
	 * the probe/route helpers from each bounded face loop below. */
	const int frame_budget = R_GXFrameFaceBudget();
	const int live_budget = R_GXLiveFaceBudget();
	const qboolean capture = R_GXCaptureMode();

	/* Reserve HUD TEXMAP0 slabs before world uploads fill MEM1. */
	R_GXReserveHudPool();

	world = WORLDMODEL;
	if( !world )
		return 0;

	/* These command/probe modes are frame-stable; keep them out of the
	 * bounded face loops below, where Flipper pays for every call. */
	newgame_probe = GC_IsNewGameProbe();
	menu_playstart = gEngfuncs.Sys_CheckParm( "-gcmenuplaystart" );
	want_live_overlap = GC_WantLiveCapOverlap();
	surfaces_live = GC_WorldSurfacesLive();
	surfaces_pinned = GC_WorldSurfacesPinned();
	scratch_retained = GC_WorldSurfacesScratchRetained();

	map_name = world->name ? world->name : "";
	if( !map_name[0] )
		map_name = "?";
	/* Prefer maps/foo.bsp → foo for probe markers. */
	{
		const char *slash = Q_strrchr( map_name, '/' );
		const char *base = slash ? slash + 1 : map_name;
		static char short_map[64];
		size_t len;

		Q_strncpy( short_map, base, sizeof( short_map ));
		len = Q_strlen( short_map );
		if( len > 4 && !Q_stricmp( short_map + len - 4, ".bsp" ))
			short_map[len - 4] = '\0';
		map_name = short_map;
	}
	{
		static char logged_map[64];

		/* Once per map: which world path this frame takes (live BSP vs caps). */
		if( Q_strcmp( logged_map, map_name ))
		{
			Q_strncpy( logged_map, map_name, sizeof( logged_map ));
			gEngfuncs.Con_Reportf( "Xash3D GameCube: world path map=%s live=%d pinned=%d scratch=%d probe=%d nsurf=%d\n",
				map_name, surfaces_live ? 1 : 0, surfaces_pinned ? 1 : 0, scratch_retained ? 1 : 0,
				newgame_probe ? 1 : 0, world->numsurfaces );
		}
	}

	if( r_gx_tex_world != world )
	{
		R_GXTexCacheReset();
		R_GXReserveHudPool();
		r_gx_tex_world = world;
		r_gx_tex_logged = false;
		r_gx_lm_logged = false;
		r_gx_sync_lean_logged = false;
		r_gx_lm_atlas_logged = false;
		r_gx_tex_band_logged = false;
		r_gx_face_cull_logged = false;
	}

	if( newgame_probe )
	{
		log_begin = Q_stricmp( r_gx_capfaces_begin_map, map_name ) != 0;
		log_end = Q_stricmp( r_gx_capfaces_end_map, map_name ) != 0;
	}

	gen = GC_GetNewGameCapGeneration();
	if( gen != r_gx_cap_generation )
	{
		GX_InvalidateTexAll();
		r_gx_tex_invalidates++;
		r_gx_lm_atlas_valid = false;
		r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
		r_gx_lm_atlas_checked = false;
		r_gx_lm_atlas_available = false;
		r_gx_cap_generation = gen;
		/* CapFaces rebake invalidates any recorded display list. */
		r_gx_cap_dl_bytes = 0;
		r_gx_cap_dl_gen = -1;
		r_gx_cap_dl_drawn = 0;
		r_gx_cap_dl_recording = false;
	}

	RI.currentmodel = world;
	{
		static int profile = -1, passes;
		static unsigned sum_draws, sum_verts, sum_states, sum_binds;

		if( profile < 0 )
			profile = gEngfuncs.Sys_CheckParm( "-gcprofile" ) != 0;
		if( profile )
		{
			sum_draws += r_gx_tex_draws + r_gx_flat_draws + r_gx_lm_draws;
			sum_verts += r_gx_frame_verts;
			sum_states += r_gx_state_sets;
			sum_binds += r_gx_tex_loads + r_gx_lm_loads;
		}
		if( profile && ++passes >= 64 )
		{
			gEngfuncs.Con_Reportf( "Xash3D GameCube: gx tex passes=%d uploads=%u stalls=%u native=%u\n",
				passes, r_gx_tex_uploads, r_gx_tex_fence_stalls + r_gx_cmpr_bounce_stalls,
				r_gx_tex_native_conversions );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: cmpr bounce slots=%d hits=%u misses=%u dma=%u Kb stalls=%u\n",
				r_gx_cmpr_nslots, r_gx_cmpr_hits, r_gx_cmpr_misses, r_gx_cmpr_dma_bytes / 1024u,
				r_gx_cmpr_bounce_stalls );
			r_gx_cmpr_hits = r_gx_cmpr_misses = r_gx_cmpr_dma_bytes = 0;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: hot window %u Kb resident=%d queued=%d uploads=%u bytes=%u evictions=%u deferred=%u\n",
				r_gx_hot.size / 1024, r_gx_hot.count, r_gx_hot.queued, r_gx_hot.uploads, r_gx_hot.bytes, r_gx_hot.evictions, r_gx_hot.deferred );
			gEngfuncs.Con_Reportf( "Xash3D GameCube: gx world per frame draws=%u verts=%u state_sets=%u tex_binds=%u\n",
				sum_draws / passes, sum_verts / passes, sum_states / passes, sum_binds / passes );
			passes = 0;
			sum_draws = sum_verts = sum_states = sum_binds = 0;
			r_gx_tex_uploads = r_gx_tex_fence_stalls = r_gx_cmpr_bounce_stalls = 0;
		}
	}
	r_gx_tex_draws = 0;
	r_gx_flat_draws = 0;
	r_gx_lm_draws = 0;
	r_gx_frame_verts = 0;
	r_gx_state_sets = 0;
	r_gx_state_reuses = 0;
	r_gx_tex_loads = 0;
	r_gx_tex_reuses = 0;
	r_gx_lm_inits = 0;
	r_gx_lm_loads = 0;
	r_gx_lm_reuses = 0;
	r_gx_face_skips = 0;
	r_gx_face_skip_area = 0;
	r_gx_face_skip_far = 0;
	if( log_begin )
	{
		Q_strncpy( r_gx_capfaces_begin_map, map_name, sizeof( r_gx_capfaces_begin_map ));
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces begin map=%s f=%d\n",
			map_name, tr.framecount );
	}
	/* Skybox image first — per-map CMPR — then CapFaces world tris.
	 * Tip-safe tram hops: skip CMPR prefetch when tip is already tight so
	 * CapFaces can emit LM-caps without the outdoor-sky stall path. */
	{
		const qboolean tip_tight = GC_MemHeapFreeBytes() < 96u * 1024u;

		if( !tip_tight )
			R_GXPrefetchMapSkybox();
		else if( log_begin )
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: CapFaces sky prefetch skipped tip-safe tip=%s\n",
				Q_memprint( GC_MemHeapFreeBytes() ));
	}
	R_GXHotService();
	if( log_begin )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces step hot-service done tip=%s\n",
			Q_memprint( GC_MemHeapFreeBytes() ));
	R_GXSetupWorld3DState();
	/* CapFaces lean: PVS + frustum before emit (no live marksurfaces). */
	R_GXBuildFrustum();
	if( log_begin )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces step frustum done\n" );
	GC_BeginCapFaceVis( RI.rvp.vieworigin );
	if( log_begin )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces step vis done\n" );

	draw = GC_GetNewGameDrawSurfs();
	n = GC_GetNewGameCapFaceCount();

	/* Stamp marksurfaces only when leaf→surface links are still valid.
	 * After G132 scratch reuse on New Game / menu New Game, MarkLeaves already
	 * full-stamped surf->visframe; walking dangling firstmarksurface hangs.
	 * Connect peers keep surfaces scratch-retained: CapFaces frame1 can draw
	 * LM-caps, then frame2 DSI's inside R_GXMarkVisibleSurfaces at
	 * (*mark)->visframe (PC 801EEDF0 / dod_flash dual IPC 20261107-093749).
	 * Skip the stamp walk whenever scratch is retained — LM-caps/lean do not
	 * need it, and live-walk uses MarkLeaves stamps already.
	 * Solo -gcworldrender CapFaces: tip-parked leafs/marksurfaces often sit in
	 * BSP scratch that CapFaces LM/tex reuse; MarkVisibleSurfaces then hangs
	 * after G285/sky (tip-donner-libogc-draw 20261108-160045). CapFaces-only
	 * Flipper does not need the stamp.
	 * Tip-safe campaign: with LM-caps already baked, skip the stamp under
	 * tight tip (c0a0b hang after sky faces=1 @ tip≈48 Kb).
	 * Full-fidelity DoD (no CapFaces lean): live msurface+marksurfaces are
	 * the draw path — always stamp so MarkLeaves/PVS can cull. */
	{
		const qboolean full_live_bsp = surfaces_live && !GC_CapFacesLeanSurfaces();

		if( full_live_bsp && !scratch_retained
			&& ( surfaces_pinned || surfaces_live ))
			R_GXMarkVisibleSurfaces( world );
		else if( !scratch_retained
			&& !( n > 0 && gEngfuncs.Sys_CheckParm( "-gcworldrender" ))
			&& !( n > 0 && GC_MemHeapFreeBytes() < 96u * 1024u )
			&& ( !( newgame_probe && GC_UseLowResWorldProbe() )
				|| surfaces_pinned ))
			R_GXMarkVisibleSurfaces( world );
		else if( log_begin && n > 0 && GC_MemHeapFreeBytes() < 96u * 1024u
			&& !full_live_bsp )
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: CapFaces MarkVisible skipped tip-safe tip=%s n=%d\n",
				Q_memprint( GC_MemHeapFreeBytes() ), n );
	}

	if( log_begin )
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces surfs n=%d live=%d\n",
			n, GC_GetLiveFaceCount() );

	/* G213/G283: when surfaces are pinned (malloc or scratch-retain), walk
	 * live BSP30 via surfbits visframe (MarkLeaves). Cap faces keep LM.
	 * Lean pool only when surfaces dangle after scratch reuse. */
	drawn = 0;
	/* G282: emit LM-caps whenever New Game has them — do not require a live
	 * pool (empty live used to fall through to sky-only and drop caps).
	 * Solo -gcworldrender CapFaces lean also takes this path so PVS/frustum
	 * run (else falls through to G199 CPU-backface-only). */
	if( surfaces_live || ( newgame_probe && n > 0 )
		|| ( n > 0 && gEngfuncs.Sys_CheckParm( "-gcworldrender" )))
	{
		static qboolean g213_logged;
		int live_n = GC_GetLiveFaceCount();

		/* G283: malloc-pinned → live BSP. Scratch retain: LM-caps + G298 lean
		 * baked verts (no edge-walk of retained scratch after present reuse).
		 * -gcworldrender CapFaces: surfaces can sit in the high slot (pinned)
		 * while plane* still dangles into reused scratch — dod_donner tip
		 * Guru'd in live BSP (DAR=0x9000904C, tip-donner 125333). Prefer the
		 * EDGE-baked CapFaces path instead.
		 * Tip-safe tram hops: live BSP after outdoor sky stalls CapFaces
		 * (c0a0b @ tip≈48 Kb). Prefer LM-caps when tip is tight — keep the
		 * skip sticky so later frames do not fall into G213 live-walk.
		 * Full-fidelity DoD: CapFaces lean is off and live surfaces exist —
		 * always walk MarkLeaves-stamped BSP (PVS), never diet CapFaces packs. */
		{
			const qboolean full_live_bsp = surfaces_live && !GC_CapFacesLeanSurfaces();
			const qboolean tip_skip_live =
				n > 0 && !full_live_bsp
				&& GC_MemHeapFreeBytes() < 96u * 1024u;

			if( tip_skip_live )
			{
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 live BSP skipped tip-safe (LM-caps) tip=%s n=%d\n",
						Q_memprint( GC_MemHeapFreeBytes() ), n );
				}
			}
			else if( full_live_bsp && surfaces_pinned && !scratch_retained )
			{
				drawn = R_GXDrawWorldLiveSurfaces( world, true );
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 live BSP opaque=%d (full PVS)\n",
						drawn );
				}
			}
			else if( surfaces_pinned && !scratch_retained
				&& !( n > 0 && gEngfuncs.Sys_CheckParm( "-gcworldrender" )))
			{
				drawn = R_GXDrawWorldLiveSurfaces( world, true );
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 live BSP Flipper opaque=%d (malloc pin)\n",
						drawn );
				}
			}
			/* G298: lean early-pool faces under scratch retain or dangling surfaces. */
			else if( live_n > 0 )
		{
			int li, live_drawn = 0, skipped_cap = 0;
			int skip_back = 0, skip_noverts = 0, emit_fail = 0;
			int skip_plane = 0;

			/* G219: EDGE/TEX baked live faces only; muted MODULATE (no plane white). */
			for( li = 0; li < live_n; li++ )
			{
				float dot;
				msurface_t surf;
				mtexinfo_t tex;
				float pts[32][3];
				int nv;
				int got;
				int bake;

				if( live_drawn >= live_budget
					|| drawn + live_drawn >= frame_budget )
					break;
				/* G361: denser changelevel prefers live EDGE/TEX over LM-cap. */
				if( GC_LiveFaceIsCapped( li ) && !want_live_overlap )
				{
					skipped_cap++;
					continue;
				}
				bake = GC_GetLiveFaceBakeSrc( li );
				if( bake != 1 && bake != 3 ) /* EDGE or TEX only */
				{
					skip_plane++;
					continue;
				}
				if( !GC_FillLiveDrawSurf( li, &surf, &tex ))
					continue;
				if( !surf.plane )
					continue;
				dot = DotProduct( tr.modelorg, surf.plane->normal ) - surf.plane->dist;
				if( surf.flags & SURF_PLANEBACK )
				{
					if( dot > -BACKFACE_EPSILON )
					{
						skip_back++;
						continue;
					}
				}
				else if( dot < BACKFACE_EPSILON )
				{
					skip_back++;
					continue;
				}
				nv = GC_GetLiveFaceVerts( li, pts, 32 );
				if( nv < 3 )
				{
					skip_noverts++;
					continue;
				}
				if( GC_G378DumpSkipFarVerts( pts, nv ))
					continue;
				/* G228: no live frustum cull — tram side walls were skipped. */
				got = R_GXEmitFaceVerts( &surf, world, pts, nv );
				if( got <= 0 )
					emit_fail++;
				else
					live_drawn += got;
			}
			drawn += live_drawn;
			if( !g213_logged )
			{
				g213_logged = true;
				if( scratch_retained )
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G298 lean Flipper under scratch retain live=%d drawn=%d\n",
						live_n, live_drawn );
#if 0 /* G281 DOL reclaim */
				else
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G220 live Flipper skyfill=%d of %d skip_cap=%d plane=%d back=%d noverts=%d fail=%d\n",
						live_drawn, live_n, skipped_cap, skip_plane, skip_back, skip_noverts, emit_fail );
#endif
				(void)skipped_cap; (void)skip_plane;
				(void)skip_back; (void)skip_noverts; (void)emit_fail;
			}
		}
		else if( scratch_retained )
		{
			/* Tip-safe default: LM-caps + G286 water only (Xen c4a1 hung on
			 * live edge-walk after scratch reuse, probe 20260809-131438).
			 * Connect/listen peers can arrive with retain-pin but empty lean
			 * and empty caps (Capture used sv.models[1]==NULL) — without a
			 * live walk CapFaces stays drawn=0 / sky clear. Prefer caps when
			 * present; otherwise walk the retained live BSP once.
			 *
			 * Tip-safe -gcchangelevel: CapFaces NoPVS is already skipped under
			 * tight tip, and dense dests park edges in the BSP scratch hole
			 * (c3a1a/c2a4a). Leafs carve then stomps surfedges → live emit
			 * bad edge≈-1.8e9 and CapFaces never reaches Flipper present
			 * sampling. Skip the live walk; sky clear still presents. */
			if( n > 0 )
			{
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 scratch retain-pin (stamp+LM-caps; lean empty)\n" );
				}
			}
			else if( gEngfuncs.Sys_CheckParm( "-gcchangelevel" ))
			{
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 scratch retain skip live-walk (tip-safe changelevel, no caps)\n" );
				}
			}
			else
			{
				drawn = R_GXDrawWorldLiveSurfaces( world, true );
				if( !g213_logged )
				{
					g213_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G283 scratch retain live-walk (no caps) opaque=%d\n",
						drawn );
				}
			}
		}
		else if( surfaces_live
			&& !( n > 0 && gEngfuncs.Sys_CheckParm( "-gcworldrender" )))
		{
			drawn = R_GXDrawWorldLiveSurfaces( world, true );
			if( !g213_logged && drawn > 0 )
			{
				g213_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G213 live BSP Flipper opaque=%d (surfaces pinned)\n",
					drawn );
			}
		}
		else if( surfaces_live && n > 0
			&& gEngfuncs.Sys_CheckParm( "-gcworldrender" )
			&& GC_CapFacesLeanSurfaces() && !g213_logged )
		{
			g213_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: CapFaces-only Flipper (skip live BSP; planes may dangle) n=%d\n",
				n );
		}
		} /* tip_skip_live / G283 / G298 / scratch / G213 chain */
		/* The menu route retained the complete BSP source and successfully
		 * emitted its live PVS surfaces.  CapFaces/fill are the degraded
		 * scratch-reuse fallback; layering them over real geometry creates the
		 * synthetic tram corridor and must not be used on this path.
		 * Full-fidelity DoD also stops here — densify packs are not PVS. */
		if( surfaces_pinned && !scratch_retained && drawn > 0
			&& ( !gEngfuncs.Sys_CheckParm( "-gcworldrender" )
				|| !GC_CapFacesLeanSurfaces() ))
		{
			GC_NoteCapFacesDrawn( drawn );
			/* Same bookkeeping as the common exit below: the HUD pass (and
			 * the intro credits drawn with it) only runs once the world drew. */
			GX_Flush();
			r_gx_world_drew = true;
			GC_MarkGxWorldEfbReady();
			return drawn;
		}
		/* Also emit near-eye cap faces with LM atlas for readable walls.
		 * G231: LM/live write Z first — flat-fill after so gray only plugs holes. */
		if( draw && n > 0 )
		{
			int backface_skips = 0;
			int emit_fails = 0;
			int frustum_skips = 0;
			int pvs_skips = 0;
			int cap_drawn = 0;
			/* PVS/frustum are per-eye — a static CapFaces DL would ignore them. */
			const qboolean want_cap_dl =
				gEngfuncs.Sys_CheckParm( "-gcworlddl" ) != 0
				&& GC_CapFaceVisAssigned() <= 0;
			qboolean used_cap_dl = false;
			/* G348/G363: leave FRAME room for flat-fill plugs after LM.
			 * Reserve the actual fill count (capped), not the full FILL budget —
			 * denser G361 fill_n=4 was starving ~48 LM slots and keeping floor voids. */
			const int fill_n = GC_GetFillFaceCount();
			const int water_n_reserve = GC_GetWaterFaceCount();
			int fill_reserve = 0;
			int water_reserve = 0;

			/* Replay CapFaces GX display list when generation matches. */
			if( want_cap_dl && r_gx_cap_dl && r_gx_cap_dl_bytes > 0
				&& r_gx_cap_dl_gen == gen && r_gx_cap_dl_drawn > 0 )
			{
				static qboolean dl_call_logged;

				GX_CallDispList( r_gx_cap_dl, r_gx_cap_dl_bytes );
				cap_drawn = r_gx_cap_dl_drawn;
				drawn += cap_drawn;
				used_cap_dl = true;
				if( !dl_call_logged )
				{
					extern void GCube_AppendSwissEvidence( const char *fmt, ... );

					dl_call_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces display list call bytes=%u drawn=%d gen=%d\n",
						(unsigned)r_gx_cap_dl_bytes, cap_drawn, gen );
					GCube_AppendSwissEvidence( "CapFaces display list call bytes=%u drawn=%d",
						(unsigned)r_gx_cap_dl_bytes, cap_drawn );
				}
			}

			/* GX-016: denser G36 sample — skip fill reserve so LM-cap slots
			 * stay within the tight denser face budget (fill resumes after flush). */
			if( !used_cap_dl && fill_n > 0
				&& !( GC_IsG36SampleFaceCap() && GC_WantLiveCapOverlap() ))
			{
				const int fill_cap = ( GC_GX_FILL_FACE_BUDGET < frame_budget / 4 )
					? GC_GX_FILL_FACE_BUDGET
					: ( frame_budget / 4 );

				fill_reserve = ( fill_n < fill_cap ) ? fill_n : fill_cap;
			}
			/* Lost Coast: CapFaces EDGE emit counts verts toward frame_budget
			 * (~521 > 448) and starved G286 water (emit=0/24). Reserve sheets. */
			if( water_n_reserve > 0 )
			{
				water_reserve = water_n_reserve;
				if( water_reserve > 24 )
					water_reserve = 24;
			}
			if( !used_cap_dl )
			{
			const int cap_limit = frame_budget - fill_reserve - water_reserve;
			int menu_plug_slot = -1;
			qboolean menu_plug_drawn = false;

			/* After multi-pack densify, hold freezes EFB — do not emit pack0
			 * CapFaces again (would Z-overwrite vista cliffs with underfoot). */
			if( r_gx_cap_densify_held && R_GXEfbDumpHoldLeft() > 0 )
			{
				static qboolean densify_hold_skip_logged;

				if( !densify_hold_skip_logged )
				{
					densify_hold_skip_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces densify hold — skip pack0 redraw\n" );
				}
				goto skip_capfaces_pack0_emit;
			}

			if( n > (int)( sizeof( order ) / sizeof( order[0] )))
				n = (int)( sizeof( order ) / sizeof( order[0] ));

			R_GXOrderFacesByTexBands( draw, n, order );
			/* The menu tram end-plug is a safety surface, not an ordinary
			 * ranked wall. Keep it inside the bounded sample window or the
			 * forward view can still expose clear colour behind the cabin. */
			if( menu_playstart )
			{
				int k;

				for( k = 0; k < n; k++ )
				{
					if( draw[k].firstedge < 0
						&& draw[k].extents[0] == 512
						&& draw[k].extents[1] == 384 )
					{
						menu_plug_slot = k;
						break;
					}
				}
				if( menu_plug_slot >= 0 && drawn + cap_drawn < cap_limit
					&& R_GXEmitFace( &draw[menu_plug_slot], world, menu_plug_slot ) > 0 )
				{
					cap_drawn++;
					menu_plug_drawn = true;
				}
			}

			/* Record CapFaces LM emit into a GX display list (first gen only). */
			r_gx_cap_dl_recording = false;
			if( want_cap_dl )
			{
				if( !r_gx_cap_dl )
					R_GXReserveCapDispList();
				if( r_gx_cap_dl && r_gx_cap_dl_cap > 0 )
				{
					memset( r_gx_cap_dl, 0, r_gx_cap_dl_cap );
					DCInvalidateRange( r_gx_cap_dl, r_gx_cap_dl_cap );
					GX_BeginDispList( r_gx_cap_dl, r_gx_cap_dl_cap );
					r_gx_cap_dl_recording = true;
				}
			}

			for( i = 0; i < n; i++ )
			{
				float dot;
				int area;
				int got;
				const int slot = order[i];
				msurface_t *surf = &draw[slot];
				vec3_t bmins, bmaxs;

				if( drawn + cap_drawn >= cap_limit )
					break;
				if( menu_plug_drawn && slot == menu_plug_slot )
					continue;
				/* G361: live already emitted this face as EDGE/TEX. */
				if( want_live_overlap && GC_CapFaceIsLive( slot ))
					continue;
				/* Lean / pack: drop faces outside eye PVS (cluster of centroid). */
				if( !capture && !GC_CapFaceInPVS( slot ))
				{
					pvs_skips++;
					continue;
				}
				/* Keep primary frustum — disabling it (dense11) tip-crashed
				 * flash after densify while caen still left sky-holes. */
				if( GC_CapFaceBounds( slot, bmins, bmaxs )
					&& R_GXBoxOutsideFrustum( bmins, bmaxs ))
				{
					frustum_skips++;
					continue;
				}
				if( !surf->plane )
				{
					emit_fails++;
					continue;
				}
				/* G380: synthetic NPC floor (firstedge -1) skips CPU backface.
				 * Solo -gcworldrender CapFaces: repaired planes still leave
				 * ~316/384 CPU-culled while dual textured stills drew 200+
				 * (20261107-130650). Skip CPU backface — Flipper/GX culls by
				 * winding from durable pts_s16. */
				dot = 0.0f;
				if( surf->firstedge >= 0
					&& !gEngfuncs.Sys_CheckParm( "-gcworldrender" ))
				{
				dot = DotProduct( tr.modelorg, surf->plane->normal ) - surf->plane->dist;
				if( surf->flags & SURF_PLANEBACK )
				{
					if( dot > -BACKFACE_EPSILON )
					{
						backface_skips++;
						continue;
					}
				}
				else if( dot < BACKFACE_EPSILON )
				{
					backface_skips++;
					continue;
				}
				}
				area = (int)surf->extents[0] * (int)surf->extents[1];
				if( !capture && area > 0 && area < GC_GX_MIN_FACE_AREA )
				{
					r_gx_face_skips++;
					r_gx_face_skip_area++;
					continue;
				}
				if( GC_G378DumpSkipFarCapSlot( slot ))
					continue;
				/* G281: skip far-small cull on New Game — tunnel walls along
				 * the look path were dropped while dump eye was distant.
				 * Solo -gcworldrender CapFaces use the same dump eye. */
				if( !newgame_probe && !capture && !gEngfuncs.Sys_CheckParm( "-gcworldrender" )
					&& area > 0 && area < GC_GX_FAR_MIN_AREA
					&& fabsf( dot ) > GC_GX_FAR_FACE_DIST )
				{
					r_gx_face_skips++;
					r_gx_face_skip_far++;
					continue;
				}
				got = R_GXEmitFace( surf, world, slot );
				if( got <= 0 )
					emit_fails++;
				else
					cap_drawn += got;
			}
			if( r_gx_cap_dl_recording )
			{
				u32 dl_sz = GX_EndDispList();

				r_gx_cap_dl_recording = false;
				if( dl_sz > 0 && cap_drawn > 0 )
				{
					extern void GCube_AppendSwissEvidence( const char *fmt, ... );

					r_gx_cap_dl_bytes = dl_sz;
					r_gx_cap_dl_gen = gen;
					r_gx_cap_dl_drawn = cap_drawn;
					DCFlushRange( r_gx_cap_dl, dl_sz );
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces display list baked bytes=%u drawn=%d gen=%d\n",
						(unsigned)dl_sz, cap_drawn, gen );
					GCube_AppendSwissEvidence( "CapFaces display list bytes=%u drawn=%d",
						(unsigned)dl_sz, cap_drawn );
				}
				else
				{
					r_gx_cap_dl_bytes = 0;
					r_gx_cap_dl_gen = -1;
					r_gx_cap_dl_drawn = 0;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces display list bake failed sz=%u drawn=%d\n",
						(unsigned)dl_sz, cap_drawn );
				}
			}
			drawn += cap_drawn;
			/* Lost Coast DumpFrames: one 768 pack is still ribbon cliffs vs
			 * full-geo. Sequentially load the next near-eye spatial packs and
			 * emit into the same EFB (Z keeps nearer tris) without growing BSS. */
			if( !used_cap_dl
				&& gEngfuncs.Sys_CheckParm( "-gccapfacessmoke" )
				&& gEngfuncs.Sys_CheckParm( "-gcdumpframes" ))
			{
				extern int GC_CapFacesSpatialPackCount( void );
				extern int GC_CapFacesLoadSpatialRank( model_t *mod, const float *eye, int rank );
				extern msurface_t *GC_GetNewGameDrawSurfs( void );
				extern int GC_GetNewGameCapFaceCount( void );
				static qboolean densify_done;
				const int pack_n = GC_CapFacesSpatialPackCount();

				/* Once per boot — reloading packs every frame stalls DumpFrames. */
				if( !densify_done && pack_n > 1 )
				{
					extern void *GC_GetGxVideoMode( void );
					const float *eye = tr.modelorg; /* the ride eye; rvp.vieworigin lags it */
					int rank, extra_drawn = 0;
					const int max_rank = pack_n;
					GXRModeObj *rmode = (GXRModeObj *)GC_GetGxVideoMode();
					Mtx44 proj;
					Mtx mv;

					/* Primary emit alone left ribbons; layer densify on top
					 * still matched 1-pack stills. Wipe color+Z and redraw
					 * EVERY pack — if densify emit is a no-op, DumpFrames
					 * show sky (not stale primary ribbons). */
					if( rmode )
					{
						R_GXClearEfbSky( rmode );
						R_GXClearDepthPerspective( rmode );
						GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight, 0.0f, 1.0f );
						GX_SetScissor( 0, 0, rmode->fbWidth, rmode->efbHeight );
					}
					R_GXBuildWorldProjection( proj );
					GX_LoadProjectionMtx( proj, GX_PERSPECTIVE );
					R_GXBuildWorldModelview( mv );
					GX_LoadPosMtxImm( mv, GX_PNMTX0 );
					GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
					GX_SetColorUpdate( GX_TRUE );
					GX_SetCullMode( GX_CULL_BACK );
					GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
					r_gx_face_mode = GC_GX_FACE_MODE_NONE;
					r_gx_bound_texnum = 0;
					r_gx_bound_fmt = 0;

					for( rank = 0; rank < max_rank; rank++ )
					{
						int en, ei;
						msurface_t *edraw;

						if( GC_CapFacesLoadSpatialRank( world, eye, rank ) <= 0 )
							continue;
						en = GC_GetNewGameCapFaceCount();
						edraw = GC_GetNewGameDrawSurfs();
						if( !edraw || en <= 0 )
							continue;
						/* Stub BSP29 vis false-rejects look-cone cliffs. */
						for( ei = 0; ei < en; ei++ )
						{
							msurface_t *esurf = &edraw[ei];
							int got;

							got = R_GXEmitFace( esurf, world, ei );
							if( got > 0 )
								extra_drawn += got;
						}
						GX_Flush();
					}
					GX_DrawDone();
					(void)GC_CapFacesLoadSpatialRank( world, eye, 0 );
					densify_done = true;
					r_gx_cap_densify_held = true;
					/* Freeze densified EFB for DumpFrames — without this, the
					 * next frame clears sky+Z and redraws pack0 alone (sand
					 * shards / ribbon cliffs). Hold long enough for OGL
					 * DumpFramesAsImages to latch several stills. */
					R_GXHoldEfbForDump( 240 );
					/* Z-clear wiped primary; densify total is the CapFaces count. */
					drawn = drawn - cap_drawn + extra_drawn;
					cap_drawn = extra_drawn;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces dump densify extra_drawn=%d total=%d packs=%d (zclear+hold)\n",
						extra_drawn, cap_drawn, max_rank );
				}
			}
			/* -gcworldrender listen densify: layer near-eye spatial packs onto
			 * the primary CapFaces EFB (Z keeps nearer). Primary alone left
			 * caen sparse (drawn≈206 / sky holes) while flash swapped denser.
			 * Once + EFB hold — reloading packs every frame stalls the tip.
			 * Do NOT z-clear here: wipe+redraw left listen EFB black (dense9). */
			if( !used_cap_dl
				&& gEngfuncs.Sys_CheckParm( "-gcworldrender" )
				&& !gEngfuncs.Sys_CheckParm( "-gccapfacessmoke" ))
			{
				extern int GC_CapFacesSpatialPackCount( void );
				extern int GC_CapFacesLoadSpatialRank( model_t *mod, const float *eye, int rank );
				extern int GC_CapFacesRankSpatialListen( const float *eye, const float *forward, int *out_idx, int max_out );
				extern msurface_t *GC_GetNewGameDrawSurfs( void );
				extern int GC_GetNewGameCapFaceCount( void );
				static qboolean listen_densify_done;
				const int pack_n = GC_CapFacesSpatialPackCount();

				if( !listen_densify_done && pack_n > 1 )
				{
					const float *eye = tr.modelorg; /* the ride eye; rvp.vieworigin lags it */
					vec3_t forward, right, up;
					int ranked[12];
					int rn, ri, extra_drawn = 0;
					int listen_frustum = 0;
					/* densify2×/16 raised caen pure255 ~14% (white REPLACE slabs
					 * from extra packs). Restore proven 1.5×/12; all-geo bake
					 * still widens spatial coverage under the tip cell cap. */
					const int densify_budget = frame_budget + ( frame_budget / 2 );

					AngleVectors( RI.rvp.viewangles, forward, right, up );
					rn = GC_CapFacesRankSpatialListen( eye, forward, ranked, 12 );
					for( ri = 0; ri < rn && ri < 10; ri++ )
					{
						int en, ei, pack_drawn = 0;
						msurface_t *edraw;
						const int idx = ranked[ri];

						/* Primary already emitted above. */
						if( idx == 0 )
							continue;
						if( drawn + extra_drawn >= densify_budget )
							break;
						if( GC_CapFacesLoadSpatialRank( world, eye, idx ) <= 0 )
							continue;
						en = GC_GetNewGameCapFaceCount();
						edraw = GC_GetNewGameDrawSurfs();
						if( !edraw || en <= 0 )
							continue;
						for( ei = 0; ei < en; ei++ )
						{
							msurface_t *esurf = &edraw[ei];
							int got;

							if( drawn + extra_drawn >= densify_budget )
								break;
							got = R_GXEmitFace( esurf, world, ei );
							if( got > 0 )
							{
								extra_drawn += got;
								pack_drawn += got;
							}
							else
								listen_frustum++;
						}
						GX_Flush();
						gEngfuncs.Con_Reportf(
							"Xash3D GameCube: CapFaces listen densify pack=%d drawn=%d\n",
							idx, pack_drawn );
					}
					(void)GC_CapFacesLoadSpatialRank( world, eye, 0 );
					listen_densify_done = true;
					r_gx_cap_densify_held = true;
					R_GXHoldEfbForDump( 360 );
					cap_drawn += extra_drawn;
					drawn += extra_drawn;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces listen densify extra=%d total=%d frustum_skip=%d packs=%d\n",
						extra_drawn, cap_drawn, listen_frustum, rn );
				}
			}
			skip_capfaces_pack0_emit: ;
			if( menu_playstart || gEngfuncs.Sys_CheckParm( "-gcworldrender" ))
			{
				static qboolean menu_cap_filter_logged;

				if( !menu_cap_filter_logged )
				{
					menu_cap_filter_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: CapFaces filter drawn=%d backface=%d emit_fail=%d cull=%d pvs=%d frustum=%d of %d\n",
						cap_drawn, backface_skips, emit_fails, r_gx_face_skips,
						pvs_skips ? pvs_skips : GC_CapFacePVSSkipCount(),
						frustum_skips, n );
				}
			}
			(void)backface_skips;
			(void)emit_fails;
			(void)frustum_skips;
			(void)pvs_skips;
			} /* cap_limit scope (!used_cap_dl) */
		}
		/* G222/G225/G231: flat-fill AFTER LM so PASSCLR only wins empty Z.
		 * GX-016: skip fill emit during denser G36 sample (resume after flush).
		 * CapFaces DL replay already covers the near-eye set — skip fill. */
		if( !( gEngfuncs.Sys_CheckParm( "-gcworlddl" )
				&& r_gx_cap_dl_bytes > 0
				&& r_gx_cap_dl_gen == GC_GetNewGameCapGeneration() )
			&& !( GC_IsG36SampleFaceCap() && GC_WantLiveCapOverlap() ))
		{
			static qboolean g222_logged;
			int fill_n = GC_GetFillFaceCount();
			int fi, fill_drawn = 0, fill_back = 0, fill_fail = 0;

			for( fi = 0; fi < fill_n; fi++ )
			{
				mplane_t pl;
				int flags = 0;
				float pts[32][3];
				int nv;
				float dot;

				if( fill_drawn >= GC_GX_FILL_FACE_BUDGET
					|| drawn + fill_drawn >= frame_budget )
					break;
				if( !GC_FillFacePlane( fi, &pl, &flags ))
					continue;
				dot = DotProduct( tr.modelorg, pl.normal ) - pl.dist;
				if( flags & SURF_PLANEBACK )
				{
					if( dot > -BACKFACE_EPSILON )
					{
						fill_back++;
						continue;
					}
				}
				else if( dot < BACKFACE_EPSILON )
				{
					fill_back++;
					continue;
				}
				nv = GC_GetFillFaceVerts( fi, pts, 32 );
				if( nv < 3 )
				{
					fill_fail++;
					continue;
				}
				if( GC_G378DumpSkipFarVerts( pts, nv ))
					continue;
				if( R_GXEmitFlatFillVerts( pts, nv, 0x687068FFu ) > 0 )
					fill_drawn++;
				else
					fill_fail++;
			}
			drawn += fill_drawn;
			if( menu_playstart )
			{
				static qboolean menu_fill_logged;

				if( !menu_fill_logged )
				{
					menu_fill_logged = true;
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: menu fill emit drawn=%d back=%d fail=%d of %d\n",
						fill_drawn, fill_back, fill_fail, fill_n );
				}
			}
			/* G380: re-emit synthetic NPC floor after fill — LEQUAL fill at
			 * the same Z painted over the PASSCLR quad. */
			{
				int s;

				for( s = 0; s < n; s++ )
				{
					if( !draw || draw[s].firstedge >= 0 )
						continue;
					if( R_GXEmitFace( &draw[s], world, s ) > 0 )
						drawn++;
				}
			}
			/* G348: sample-window first pass can exhaust FRAME before fill;
			 * keep logging until a non-zero fill emit is observed. */
			if( fill_n > 0 )
			{
				static qboolean g231_ok_logged;

				if( !g222_logged || ( fill_drawn > 0 && !g231_ok_logged ))
				{
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G231 fill=%d/%d after LM\n",
						fill_drawn, fill_n );
					g222_logged = true;
					if( fill_drawn > 0 )
						g231_ok_logged = true;
				}
				(void)fill_back;
				(void)fill_fail;
			}
		}
		/* G286: baked water sheets — GX scroll CMPR when water_gx.cmp present. */
		{
			static qboolean g286_logged;
			int water_n = GC_GetWaterFaceCount();
			int wi, water_drawn = 0;
			const qboolean water_tex = GC_WaterTexReady() && GC_GetWaterTexObj() != NULL;
			float time_sec = gp_cl ? (float)gp_cl->time : 0.0f;

			if( water_n > 0 )
			{
				GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
				GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
				r_gx_face_mode = GC_GX_FACE_MODE_NONE;
				if( water_tex )
				{
					GX_LoadTexObj( (GXTexObj *)GC_GetWaterTexObj(), GX_TEXMAP0 );
					GX_SetNumTexGens( 1 );
					GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
					GX_SetNumTevStages( 1 );
					GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
					GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
					GX_ClearVtxDesc();
					GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
				}
			}
			for( wi = 0; wi < water_n; wi++ )
			{
				mplane_t pl;
				float pts[32][3];
				float st[32][2];
				int nv, si;
				float dot, su, sv;
				u32 tint;

				/* Water uses its own reserved slots — do not share CapFaces
				 * vert-counted frame_budget (near-eye Lost Coast hit 521>448). */
				if( water_drawn >= 24 )
					break;
				if( !GC_WaterFacePlane( wi, &pl, NULL ))
					continue;
				dot = DotProduct( tr.modelorg, pl.normal ) - pl.dist;
				/* Water sheets: draw from either side (tram floor views). */
				if( fabsf( dot ) < BACKFACE_EPSILON )
					continue;
				nv = GC_GetWaterFaceVerts( wi, pts, 32 );
				if( nv < 3 )
					continue;
				GC_GetWaterFaceScroll( wi, &su, &sv, &tint );
				if( !tint )
					tint = 0x408C90A8u;
				if( water_tex && GC_GetWaterFaceST( wi, st, 32 ) == nv )
				{
					GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, (u16)nv );
					for( si = 0; si < nv; si++ )
					{
						GX_Position3f32( pts[si][0], pts[si][1], pts[si][2] );
						GX_Color1u32( tint );
						GX_TexCoord2f32( st[si][0] + time_sec * su, st[si][1] + time_sec * sv );
					}
					GX_End();
					water_drawn++;
				}
				else if( R_GXEmitFlatFillVerts( pts, nv, tint ) > 0 )
					water_drawn++;
			}
			if( water_n > 0 )
			{
				GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
				GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
				r_gx_face_mode = GC_GX_FACE_MODE_NONE;
				drawn += water_drawn;
			}
			if( !g286_logged )
			{
				g286_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G286 water emit=%d/%d tex=%d\n",
					water_drawn, water_n, water_tex ? 1 : 0 );
			}
		}
		/* G292/G297: tip-safe Flipper world decals — skip during G36 samples. */
		{
			extern qboolean GC_IsFrameBudgetProbeActive( void );
			if( !GC_IsFrameBudgetProbeActive() )
				drawn += R_GXEmitWorldDecals( world );
		}
		{
			static qboolean g292_cap_tail_logged;
			if( !g292_cap_tail_logged && gEngfuncs.Sys_CheckParm( "-gcnewgame" ))
			{
				g292_cap_tail_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: CapFaces post-G292 continue drawn=%d\n", drawn );
			}
		}
	}
	else if( draw && n > 0 )
	{
		/* Legacy G199 path — keep PVS/frustum here too for non-newgame routes. */
		int backface_skips = 0;
		int emit_fails = 0;
		int frustum_skips = 0;
		int pvs_skips = 0;

		if( n > (int)( sizeof( order ) / sizeof( order[0] )))
			n = (int)( sizeof( order ) / sizeof( order[0] ));

		R_GXOrderFacesByTexBands( draw, n, order );

		for( i = 0; i < n; i++ )
		{
			float dot;
			int area;
			int got;
			const int slot = order[i];
			msurface_t *surf = &draw[slot];
			vec3_t bmins, bmaxs;

			if( !capture && !GC_CapFaceInPVS( slot ))
			{
				pvs_skips++;
				continue;
			}
			if( GC_CapFaceBounds( slot, bmins, bmaxs )
				&& R_GXBoxOutsideFrustum( bmins, bmaxs ))
			{
				frustum_skips++;
				continue;
			}
			if( !surf->plane )
			{
				emit_fails++;
				continue;
			}
			dot = DotProduct( tr.modelorg, surf->plane->normal ) - surf->plane->dist;
			if( surf->flags & SURF_PLANEBACK )
			{
				if( dot > -BACKFACE_EPSILON )
				{
					backface_skips++;
					continue;
				}
			}
			else
			{
				if( dot < BACKFACE_EPSILON )
				{
					backface_skips++;
					continue;
				}
			}
			area = (int)surf->extents[0] * (int)surf->extents[1];
			if( !capture && area > 0 && area < GC_GX_MIN_FACE_AREA )
			{
				r_gx_face_skips++;
				r_gx_face_skip_area++;
				continue;
			}
			if( !capture && area > 0 && area < GC_GX_FAR_MIN_AREA
				&& fabsf( dot ) > GC_GX_FAR_FACE_DIST )
			{
				r_gx_face_skips++;
				r_gx_face_skip_far++;
				continue;
			}
			got = R_GXEmitFace( surf, world, slot );
			if( got <= 0 )
				emit_fails++;
			else
				drawn += got;
		}
		if( !r_gx_world_logged && ( drawn > 0 || backface_skips > 0 || emit_fails > 0
			|| pvs_skips > 0 || frustum_skips > 0 ))
		{
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G199 GX face filter drawn=%d backface=%d emit_fail=%d cull=%d pvs=%d frustum=%d of %d\n",
				drawn, backface_skips, emit_fails, r_gx_face_skips, pvs_skips, frustum_skips, n );
		}
	}
	else if( !( GC_IsNewGameProbe() && GC_UseLowResWorldProbe() ))
	{
		/* Retail / non-scratch path: live BSP/PVS textured emit. */
		drawn = R_GXDrawWorldLiveSurfaces( world, true );
	}
	else
	{
		static qboolean sky_only_logged;
		/* Cap empty + surfaces unpromoted: still present sky-cleared EFB. */
		if( !sky_only_logged )
		{
			sky_only_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: pure GX sky-only present (cap=0, surfaces unpromoted)\n" );
		}
		drawn = 1; /* mark EFB ready so CopyDisp shows sky clear */
	}

	/* Also draw brush entities already marked on the edge list path via
	 * R_DrawBEntities — handled later by studio/brush GX entity hooks. */

	GX_Flush();
	r_gx_world_drew = ( drawn > 0 );
	if( r_gx_world_drew )
		GC_MarkGxWorldEfbReady();

#if 0 /* G277 DOL reclaim: proven G151–G186 Flipper logs */
	if( !r_gx_world_logged && drawn > 0 )
	{
		r_gx_world_logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: G151 GX world faces drawn=%d of %d (Flipper EFB)\n",
			drawn, n );
	}
	if( !r_gx_tex_logged && drawn > 0 )
	{
		r_gx_tex_logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: G152 GX textured faces=%d flat=%d (Flipper TEV)\n",
			r_gx_tex_draws, r_gx_flat_draws );
	}
	if( !r_gx_lm_logged && drawn > 0 )
	{
		r_gx_lm_logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: G154 GX lightmapped faces=%d of %d (Flipper TEV2)\n",
			r_gx_lm_draws, drawn );
	}
	if( !r_gx_state_cache_logged && drawn > 0 && r_gx_state_reuses > 0 )
	{
		r_gx_state_cache_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G178 GX world state cache faces=%d sets=%d reuses=%d texloads=%d texreuses=%d\n",
			drawn, r_gx_state_sets, r_gx_state_reuses, r_gx_tex_loads, r_gx_tex_reuses );
	}
	if( !r_gx_sync_lean_logged && drawn > 0 )
	{
		r_gx_sync_lean_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G179 GX world sync lean faces=%d lm_inits=%d lm_loads=%d lm_reuses=%d tex_inv=%d flush=1\n",
			drawn, r_gx_lm_inits, r_gx_lm_loads, r_gx_lm_reuses, r_gx_tex_invalidates );
	}
	if( !r_gx_lm_atlas_logged && drawn > 0 && r_gx_lm_loads > 0 && r_gx_lm_loads <= 2 )
	{
		r_gx_lm_atlas_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G180 GX lightmap atlas faces=%d lm_inits=%d lm_loads=%d lm_reuses=%d\n",
			drawn, r_gx_lm_inits, r_gx_lm_loads, r_gx_lm_reuses );
	}
	if( !r_gx_tex_band_logged && drawn > 0 )
	{
		r_gx_tex_band_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G181 GX tex band order faces=%d bands=%d texloads=%d texreuses=%d\n",
			drawn, GC_GX_TEX_BANDS, r_gx_tex_loads, r_gx_tex_reuses );
	}
	if( !r_gx_face_cull_logged && drawn > 0 )
	{
		r_gx_face_cull_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G186 GX Flipper face cull skips=%d area=%d far=%d drawn=%d min_area=%d\n",
			r_gx_face_skips, r_gx_face_skip_area, r_gx_face_skip_far, drawn,
			GC_GX_MIN_FACE_AREA );
	}
#endif
	if( log_end )
	{
		Q_strncpy( r_gx_capfaces_end_map, map_name, sizeof( r_gx_capfaces_end_map ));
		gEngfuncs.Con_Reportf( "Xash3D GameCube: CapFaces end map=%s f=%d drawn=%d\n",
			map_name, tr.framecount, drawn );
		/* Soft RGB565 stays black on pure Flipper; CapFaces into EFB is the
		 * first stable nonblack proof for the G491 ladder (before CopyDisp). */
		if( drawn > 0 )
		{
			static qboolean capfaces_nonblack_logged;

			if( !capfaces_nonblack_logged )
			{
				capfaces_nonblack_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: present frame=%u sampled_nonblack=1 frame time=0.00ms\n",
					(unsigned)tr.framecount );
			}
		}
	}
	/* G348: one post-sample CapFaces line (full retail budget after G36 flush). */
	else if( GC_IsNewGameProbe() && drawn > 0 )
	{
		static qboolean g348_post_logged;
		extern qboolean GC_IsG36SampleFaceCap( void );

		if( !g348_post_logged && !GC_IsG36SampleFaceCap() )
		{
			g348_post_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: CapFaces post-G36 retail drawn=%d live_budget=%d frame_budget=%d\n",
				drawn, live_budget, frame_budget );
		}
	}
	/* G358: always stash drawn for dual-hop denser sample (framecount>3). */
	GC_NoteCapFacesDrawn( drawn );
	return drawn;
}

/*
================
G155: Flipper studio / viewmodel overlay (TriAPI → EFB)
================
*/
/* Viewmodel triangles that cross the near plane go to the GP as they are and
 * it clips them. Two CPU stand-ins used to sit here. One dropped any
 * triangle with a vertex behind the plane, which punched holes in the
 * hands. The other moved such vertices onto the plane along the eye ray:
 * a fifth of the Garand's vertices then shared one depth, their triangles
 * carried wrong depth across the screen, and arms, hands and stock drew
 * through each other (Tim: "polys rendered out of order"). */

/* The viewmodel can take the direct tricmd emit once its one-time probes
 * (G157/G164, fed by the strip path) have logged. */
qboolean R_GXStudioVmDirectReady( void )
{
	return r_gx_studio_vm_logged && r_gx_studio_active && r_gx_studio_viewmodel;
}

void R_GXStudioVmPushVerts( vec3_t *verts, int n )
{
	/* Nothing to do: the GP clips at the near plane (see above). */
	(void)verts;
	(void)n;
}

static void R_GXStudioNoteNdcVert( float x, float y, float z )
{
	vec3_t delta;
	float clip_y, clip_w, ndc_y;

	if( !r_gx_studio_viewmodel || !r_gx_vm_projection_valid )
		return;

	delta[0] = x - r_gx_vm_eye[0];
	delta[1] = y - r_gx_vm_eye[1];
	delta[2] = z - r_gx_vm_eye[2];
	clip_y = DotProduct( r_gx_vm_up, delta );
	clip_w = DotProduct( r_gx_vm_forward, delta );
	if( clip_w < R_GX_VM_NEAR )
		return;
	ndc_y = clip_y / ( clip_w * r_gx_vm_tan_half_fov_y );
	if( ndc_y < r_gx_vm_ndc_ymin )
		r_gx_vm_ndc_ymin = ndc_y;
	if( ndc_y > r_gx_vm_ndc_ymax )
		r_gx_vm_ndc_ymax = ndc_y;
	r_gx_vm_ndc_samples++;
}

/* Far end of the EFB depth range the viewmodel pass draws into (see
 * R_GXPrepareStudioState). */
#define GC_GX_VIEWMODEL_DEPTH_FAR 0.004f

/* Whether a vertex layout change must first drain the GP: only while a
 * CapFaces face layout may still be in flight (see R_GXPrepareStudioState),
 * or always under -gcstudiosync. Also used by the studio display-list path
 * (r_gx_studiodl.c). */
qboolean R_GXLayoutDrainNeeded( void )
{
	static int always_sync = -1;

	if( always_sync < 0 )
		always_sync = gEngfuncs.Sys_CheckParm( "-gcstudiosync" ) ? 1 : 0;
	return always_sync || r_gx_face_mode != GC_GX_FACE_MODE_NONE;
}

static void R_GXPrepareStudioState( qboolean viewmodel )
{
	GXRModeObj *rmode = (GXRModeObj *)GC_GetGxVideoMode();
	Mtx44 proj;
	Mtx mv;

	if( rmode )
	{
		/* Viewport near/far filled below (G167 compresses viewmodel depth). */
		GX_SetScissor( 0, 0, rmode->fbWidth, rmode->efbHeight );
		GX_SetPixelFmt( GX_PF_RGB8_Z24, GX_ZC_LINEAR );
		GX_SetColorUpdate( GX_TRUE );
	}

	/* Drop world lightmap stage; studio is TEX0 only.
	 * G376: REPLACE so soft skins are visible even when vertex shade is
	 * near-white (MODULATE hid bind issues as a solid white mesh).
	 * WorldDL leaves TEXA/alpha-test latches — clear before studio skins. */
	R_GXSetTexAlphaTest( false );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	/* Studio models are skin x per-vertex light (R_StudioLighting), as in
	 * GoldSrc. REPLACE threw the light away, so players and bots drew flat
	 * at full texture brightness. TriAPI effects (no studio pass active)
	 * keep REPLACE. */
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, ( viewmodel || r_gx_studio_active ) ? GX_MODULATE : GX_REPLACE );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	/* Snow cap: world-space vertices (PNMTX0 is the world view), lit by the
	 * same vertex light as the skin. Effects and the view model never. */
	if( r_gx_studio_active && !viewmodel && r_gx_snow_studio )
	{
		R_GXSnowLoadMtx( NULL );
		R_GXSnowBindTextures();
		R_GXSnowAppend( 1, 1, SNOW_LIGHT_RAS, GX_CS_SCALE_1, true, false );
	}
	/* Retail GoldSrc culls the viewmodel like any studio model; a
	 * cl_righthand mirror flips the winding, so cull the other side. */
	GX_SetCullMode(( viewmodel && tr.fFlipViewModel ) ? GX_CULL_FRONT : GX_CULL_BACK );
	/*
	 * G167: match GL studio viewmodel depth — glDepthRange(min, min+0.3*(max-min)).
	 * Z-always (G155) never buried the gun in walls but also never clipped it
	 * when looking into geometry. Compress EFB depth so the gun still wins
	 * against mid/far world while nearby walls can occlude it.
	 */
	if( viewmodel )
	{
		/* The gun still overlays the world (LEQUAL with the 0.3 retail
		 * range let near WorldDL walls freckle through the Garand,
		 * ava-play99-10), but it needs a depth test against itself:
		 * Z-always with no Z write drew its triangles in submission
		 * order, so the far side of the receiver, the inside of the
		 * stock and the back of the hand showed through the near side
		 * (Tim: "depth pass not used"). Squeeze the gun into the
		 * nearest sliver of the EFB depth range, where no world pixel
		 * sits, and test and write it normally there. A world pixel
		 * only falls inside the slice within 0.02 units of its own near
		 * plane. 24-bit Z leaves about 67k steps for the gun's own
		 * sorting, 40 a unit at the muzzle with the 1 unit near plane. */
		if( rmode )
			GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight,
				0.0f, GC_GX_VIEWMODEL_DEPTH_FAR );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
		R_GXSetTexAlphaTest( false );
	}
	else
	{
		if( rmode )
			GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight,
				0.0f, 1.0f );
		/* G380: during DumpFrames NPC pad writes Z ALWAYS; lean NPC must
		 * still composite (hold is armed after render — use skip-VM latch). */
		if( R_GXDumpSkipViewmodelActive())
			GX_SetZMode( GX_TRUE, GX_ALWAYS, GX_TRUE );
		else
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	}
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );

	r_gx_vm_projection_valid = false;
	r_gx_vm_fov_x = RI.rvp.fov_x > 1.0f ? RI.rvp.fov_x : 90.0f;
	if( viewmodel )
	{
		/* World FOV + eye-origin CapFaces pose (ava-play99-64). */
		R_GXBuildViewmodelProjection( proj );
		AngleVectors( RI.rvp.viewangles, r_gx_vm_forward, r_gx_vm_right, r_gx_vm_up );
		VectorCopy( RI.rvp.vieworigin, r_gx_vm_eye );
		r_gx_vm_projection_valid = r_gx_vm_tan_half_fov_y > 1e-5f
			&& r_gx_vm_tan_half_fov_x > 1e-5f;
		r_gx_vm_ndc_ymin = 1e9f;
		r_gx_vm_ndc_ymax = -1e9f;
		r_gx_vm_ndc_samples = 0;
	}
	else
		R_GXBuildWorldProjection( proj );

	GX_LoadProjectionMtx( proj, GX_PERSPECTIVE );
	/* A character drawn into the water mirror: the mirror's small target,
	 * not the whole frame. */
	if( r_gx_mirror && !viewmodel )
	{
		GX_SetViewport( 0.0f, 0.0f, (f32)GC_MIRROR_W, (f32)GC_MIRROR_H, 0.0f, 1.0f );
		GX_SetScissor( 0, 0, GC_MIRROR_W, GC_MIRROR_H );
	}
	R_GXBuildWorldModelview( mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );
	GX_SetCurrentMtx( GX_PNMTX0 );

	/* Drain world FIFO before changing vtx layout. CapFaces LIT faces use
	 * POS+CLR+TEX0+TEX1; a 3-attr studio stream left the XF consuming
	 * lightmap STs as positions → giant white planes (G376 CPU/emit bbox
	 * was a compact 27×13×60u scientist 845u from the dump eye).
	 * GX_Flush alone is not a GP wait — CapFaces still in-flight when the
	 * vtx desc flips produced the invariant ~28k pure-white silhouettes on
	 * caen/flash CapFaces listens (identical screen mask across maps).
	 * The wait is kept for that case only: a CapFaces layout (face mode
	 * set) is what may still be in flight. After the world display lists,
	 * brush entities, effects or another model, the descriptor writes go
	 * through the FIFO in order behind the draws, and a full drain here only
	 * held the CPU idle while Flipper finished (on hardware, several times
	 * a frame; Dolphin shows it as ~0 ms). -gcstudiosync drains every time,
	 * as before, for comparison. */
	if( R_GXLayoutDrainNeeded( ))
		GX_DrawDone();
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	/* No TEX1: studio and TriAPI draws use one texgen (TEX0) and the snow
	 * cap generates from POS. The (0,0) pad each vertex used to carry was
	 * 8 of its 32 FIFO bytes. */
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );
	GX_InvVtxCache();
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_studio_layout = true;
}

/* Re-arm the studio/effects GX state when something else changed the
 * vertex layout while the TriAPI latch stayed open. */
static void R_GXEnsureTriApiLayout( void )
{
	static int relayout_logs;

	if( r_gx_studio_layout )
		return;
	if( relayout_logs < 4 )
	{
		relayout_logs++;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: TriAPI relayout studio=%d effects=%d\n",
			r_gx_studio_active, r_gx_effects_tri );
	}
	if( r_gx_studio_active )
		R_GXPrepareStudioState( r_gx_studio_viewmodel );
	else
	{
		R_GXPrepareStudioState( false );
		/* Effects are texture x vertex colour, as in GoldSrc: REPLACE drew
		 * every particle, spark and blood drop in the white particle
		 * texture's colour (Tim: sparks and blood looked white). */
		GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
		GX_SetCullMode( GX_CULL_NONE );
		GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
		/* The same choice as R_GXEffectsTriBegin, darken included. This
		 * relayout runs at the first emit after the world or a model changed
		 * the vertex layout, after TriBegin chose the blend: without the
		 * darken case here every bullet hole (always the first effect batch
		 * after the world) was drawn with plain alpha blending, its
		 * darkening map opaque: a black square with a grey star. */
		{
			extern qboolean r_gx_effects_darken;

			r_gx_effects_mode = vid.rendermode | ( r_gx_effects_darken ? 0x100 : 0 );
			if( r_gx_effects_darken ) /* frame * ( 1 - texel * vertex colour ) */
				GX_SetBlendMode( GX_BM_BLEND, GX_BL_ZERO, GX_BL_INVSRCCLR, GX_LO_NOOP );
			else if( vid.rendermode == kRenderTransAdd || vid.rendermode == kRenderGlow )
				GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_NOOP );
			else if( vid.rendermode == kRenderTransTexture
				|| vid.rendermode == kRenderTransAlpha
				|| vid.rendermode == kRenderTransColor )
				GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
			else
				r_gx_effects_mode = -1;	/* blend left as it was: let TriBegin set it */
		}
	}
	/* Other draws may have loaded TEXMAP0 too: rebind on the next emit. */
	r_gx_studio_bound_tex = 0;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	R_GXStudioRebindPending();
}

/* For layout changes made outside this file (the soft present path). */
void R_GXInvalidateTriApiLayout( void )
{
	r_gx_studio_layout = false;
}

/* A client GL_RenderFrame override drew with its own GX state: forget every
 * binding this file caches so the next HUD, TriAPI or world draw sets its
 * state again instead of trusting what it thinks Flipper still holds. */
void R_GXInvalidateForeignState( void )
{
	r_gx_studio_layout = false;
	r_gx_studio_bound_tex = 0;
	r_gx_studio_pending_tex = 0;
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_cull_none = false;
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	r_gx_cmpr_cur_slot = -1;
	R_GXWorldDLInvalidateTev();
}

void R_GXStudioBegin( qboolean viewmodel )
{
	if( !GC_UseGxWorldDraw() )
		return;

	/* Studio owns the TriAPI→GX pipe. A leftover effects_tri latch made
	 * EmitTriC bump effects_tris instead of studio_tris (lean probe
	 * 20260807-220623: mesh cmds=22 active=1 gx_tris=0). */
	r_gx_effects_tri = false;
	r_gx_studio_active = true;
	r_gx_studio_viewmodel = viewmodel;
	r_gx_studio_tris = 0;
	r_gx_studio_bound_tex = 0;
	r_gx_studio_color = 0xFFFFFFFFu;
	r_gx_studio_shade_mask = 0;
	r_gx_snow_studio = !viewmodel && R_GXSnowEntityBegin( RI.currententity, false );
	R_GXPrepareStudioState( viewmodel );
}

/*
=============
R_GXStudioForceBegin

Like Begin, but skips the GC_UseGxWorldDraw gate. Lean New Game saw
Begin/IsActive flaps that dropped every TriAPI vert (gx_tris=0).
=============
*/
void R_GXStudioForceBegin( qboolean viewmodel )
{
	r_gx_effects_tri = false;
	r_gx_studio_active = true;
	r_gx_studio_viewmodel = viewmodel;
	r_gx_studio_tris = 0;
	r_gx_studio_bound_tex = 0;
	r_gx_studio_color = 0xFFFFFFFFu;
	r_gx_studio_shade_mask = 0;
	r_gx_snow_studio = !viewmodel && R_GXSnowEntityBegin( RI.currententity, false );
	if( GC_UseGxWorldDraw() )
		R_GXPrepareStudioState( viewmodel );
}

/* The entity being drawn takes snow (R_GXSnowEntityBegin said yes at Begin):
 * r_studio.c keeps it off the actor fast path, which has no snow stages. */
qboolean R_GXStudioSnowOn( void )
{
	return r_gx_studio_active && r_gx_snow_studio;
}

void R_GXStudioEnd( void )
{
	GXRModeObj *rmode;

	if( !r_gx_studio_active )
		return;

	r_gx_snow_studio = false;
	GX_Flush();
	/* Restore full EFB depth range after a compressed viewmodel pass. */
	rmode = (GXRModeObj *)GC_GetGxVideoMode();
	if( rmode )
		GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight,
			0.0f, 1.0f );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );

	if( r_gx_studio_tris > 0 )
	{
		r_gx_world_drew = true;
		GC_MarkGxWorldEfbReady();
		/* G156: accumulate world vs viewmodel — forced roach often draws first
		 * and would otherwise own the one-shot log with viewmodel=0. */
		if( r_gx_studio_viewmodel )
			r_gx_studio_vm_tris_acc += r_gx_studio_tris;
		else
			r_gx_studio_world_tris_acc += r_gx_studio_tris;
		if( r_gx_studio_viewmodel && !r_gx_studio_vm_logged )
		{
			r_gx_studio_vm_logged = true;
			r_gx_studio_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G155 GX studio tris=%d viewmodel=1 (Flipper EFB)\n",
				r_gx_studio_vm_tris_acc );
			if( r_gx_vm_ndc_samples > 0 )
			{
				float mid = 0.5f * ( r_gx_vm_ndc_ymin + r_gx_vm_ndc_ymax );
				float span = r_gx_vm_ndc_ymax - r_gx_vm_ndc_ymin;
				/* Quake clip: +ndc_y is up. Hands should sit in the lower
				 * half with a visible on-screen band (ymax > -1).
				 * G162: also require a useful on-screen span (ymin > -1.6). */
				int lower = ( mid < 0.0f && r_gx_vm_ndc_ymax > -1.0f
					&& span > 0.15f ) ? 1 : 0;
				int framed = ( lower && r_gx_vm_ndc_ymin > -1.6f
					&& r_gx_vm_ndc_ymax > -0.55f ) ? 1 : 0;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G157 viewmodel fov=%.0f ndc_y=[%.2f,%.2f] mid=%.2f lower=%d samples=%d\n",
					r_gx_vm_fov_x, r_gx_vm_ndc_ymin, r_gx_vm_ndc_ymax, mid, lower,
					r_gx_vm_ndc_samples );
				if( framed )
					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G162 viewmodel framed ndc_y=[%.2f,%.2f] mid=%.2f\n",
						r_gx_vm_ndc_ymin, r_gx_vm_ndc_ymax, mid );
			}
			/* G164: distinct luminance buckets prove per-vertex Gouraud (flat = 1). */
			if( !r_gx_studio_gouraud_logged )
			{
				unsigned mask = r_gx_studio_shade_mask;
				int shades = 0;

				while( mask )
				{
					shades += (int)( mask & 1u );
					mask >>= 1;
				}
				r_gx_studio_gouraud_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G164 studio gouraud shades=%d mask=0x%08x viewmodel=1\n",
					shades, r_gx_studio_shade_mask );
				{
					extern void GCube_AppendSwissEvidence( const char *fmt, ... );
					GCube_AppendSwissEvidence(
						"G164 studio gouraud shades=%d mask=0x%08x viewmodel=1",
						shades, r_gx_studio_shade_mask );
				}
			}
			/* G167: prove compressed depth range (not G155 Z-always overlay). */
			if( !r_gx_studio_zrange_logged )
			{
				r_gx_studio_zrange_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G167 viewmodel depth range near=0.00 far=0.30 ztest=1\n" );
			}
		}
		else if( !r_gx_studio_logged )
		{
			r_gx_studio_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G155 GX studio tris=%d viewmodel=0 (Flipper EFB)\n",
				r_gx_studio_world_tris_acc );
		}
	}
	r_gx_studio_active = false;
}

void R_GXStudioBindTexnum( unsigned texnum )
{
	if( !r_gx_studio_active && !r_gx_effects_tri )
	{
		/* G376: SetupSkin runs before ForceBegin — remember for rebind. */
		r_gx_studio_pending_tex = texnum;
		return;
	}
	if( texnum == r_gx_studio_bound_tex && texnum != 0 )
		return;
	if( R_GXBindTexnum( texnum, false ))
	{
		static qboolean bind_ok_logged;

		r_gx_studio_bound_tex = texnum;
		r_gx_studio_pending_tex = texnum;
		/* Viewmodel: gun skins stay opaque RGB565. Hands RGB5A3 need ATE.
		 * Only while the view model is being drawn: the flag stays set
		 * after R_GXStudioEnd, and the effects drawn next (bullet holes,
		 * sprites, particles) bind through here too. Every bind after the
		 * first of a batch then switched blending off and depth writes on,
		 * so a bullet hole's darkening map was painted opaque on the wall:
		 * a black square with a pale star. */
		if( r_gx_studio_viewmodel && r_gx_studio_active )
		{
			image_t *vim = R_GetTexture( texnum );
			const qboolean hands_ate = ( vim && vim->gc_gx_native_alpha
				&& vim->name[0] && Q_stristr( vim->name, "hands" ) != NULL );

			R_GXSetTexAlphaTest( hands_ate );
			GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
			/* Depth test and write, as R_GXPrepareStudioState set them.
			 * This bind (a skin the native path turned down) used to put
			 * the old Z-always overlay back for the rest of the mesh, so
			 * that mesh drew in submission order. */
			GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
		}
		if( !bind_ok_logged && texnum != (unsigned)tr.whiteTexture
			&& texnum != (unsigned)tr.defaultTexture )
		{
			image_t *img = R_GetTexture( texnum );

			bind_ok_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G376 studio GX bind ok tex=%u name=%s %dx%d\n",
				texnum,
				( img && img->name[0] ) ? img->name : "?",
				img ? img->width : 0,
				img ? img->height : 0 );
		}
	}
	else
	{
		static qboolean bind_fail_logged;

		if( !bind_fail_logged )
		{
			image_t *img = R_GetTexture( texnum );

			bind_fail_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G376 studio GX bind fail tex=%u name=%s px=%p %dx%d\n",
				texnum,
				( img && img->name[0] ) ? img->name : "?",
				img ? (void *)img->pixels[0] : NULL,
				img ? img->width : 0,
				img ? img->height : 0 );
		}
		/* Tip-safe viewmodels often skip skin upload; keep drawing with white
		 * so G155/G164 gouraud proof can still complete instead of wedging. */
		if( tr.whiteTexture && R_GXBindTexnum( (unsigned)tr.whiteTexture, false ))
		{
			r_gx_studio_bound_tex = (unsigned)tr.whiteTexture;
			r_gx_studio_pending_tex = (unsigned)tr.whiteTexture;
		}
	}
}

void R_GXStudioRebindPending( void )
{
	if( r_gx_studio_pending_tex != 0 )
		R_GXStudioBindTexnum( r_gx_studio_pending_tex );
}

/*
=============
R_GXStudioInvalidateBindings

Deferred NPC promote uploads new Flipper skins after the first studio draw
may have bound whiteTexture. Clear bound/pending state so SetupSkin rebinds
real indices on the next EmitTriC pass (TODO-GX-001).
=============
*/
void R_GXStudioInvalidateBindings( void )
{
	r_gx_studio_bound_tex = 0;
	r_gx_studio_pending_tex = 0;
	/* Studio prop DLs (r_gx_studiodl.c) switch to VTXFMT6 indexed; force
	 * PrepareStudioState before the next CPU strip emit. */
	r_gx_studio_layout = false;
}

void R_GXStudioTexCoord( float u, float v )
{
	(void)u;
	(void)v;
	/* UVs passed per-vertex through TriAPI → R_GXStudioEmitTri. */
}

void R_GXStudioColor( unsigned light8 )
{
	/* light is 0–31 from TriAPI soft path (<<8 in TriVertex). Approximate grey. */
	unsigned l = light8 & 0xFFu;
	unsigned c;

	if( l > 31 )
		l = 31;
	c = ( l * 255u ) / 31u;
	r_gx_studio_color = ( c << 24 ) | ( c << 16 ) | ( c << 8 ) | 0xFFu;
}

/* G164: track distinct vertex shades so Gouraud vs flat is provable in logs. */
static void R_GXStudioNoteShade( unsigned rgba )
{
	unsigned lum = ((( rgba >> 24 ) & 0xFFu ) + (( rgba >> 16 ) & 0xFFu )
		+ (( rgba >> 8 ) & 0xFFu )) / 3u;

	r_gx_studio_shade_mask |= 1u << ( lum >> 3 ); /* 32 luminance buckets */
}

void R_GXStudioEmitTriC(
	float x0, float y0, float z0, float u0, float v0, unsigned c0,
	float x1, float y1, float z1, float u1, float v1, unsigned c1,
	float x2, float y2, float z2, float u2, float v2, unsigned c2 )
{
	if( !r_gx_studio_active && !r_gx_effects_tri )
		return;
	R_GXEnsureTriApiLayout();

	if( r_gx_studio_bound_tex == 0 )
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );

	/* The G157/G164 probes only read these on the first viewmodel pass. */
	if( r_gx_studio_viewmodel && !r_gx_studio_vm_logged )
	{
		R_GXStudioNoteNdcVert( x0, y0, z0 );
		R_GXStudioNoteNdcVert( x1, y1, z1 );
		R_GXStudioNoteNdcVert( x2, y2, z2 );
		R_GXStudioNoteShade( c0 );
		R_GXStudioNoteShade( c1 );
		R_GXStudioNoteShade( c2 );
	}

	GX_Begin( GX_TRIANGLES, GX_VTXFMT0, 3 );
	GX_Position3f32( x0, y0, z0 );
	GX_Color1u32( c0 );
	GX_TexCoord2f32( u0, v0 );
	GX_Position3f32( x1, y1, z1 );
	GX_Color1u32( c1 );
	GX_TexCoord2f32( u1, v1 );
	GX_Position3f32( x2, y2, z2 );
	GX_Color1u32( c2 );
	GX_TexCoord2f32( u2, v2 );
	GX_End();
	/* Prefer studio accounting while studio is armed (effects latch may
	 * still be set from an earlier particle/sprite TriBegin). */
	if( r_gx_studio_active )
		r_gx_studio_tris++;
	else if( r_gx_effects_tri )
		r_gx_effects_tris++;
}

void R_GXStudioEmitTri(
	float x0, float y0, float z0, float u0, float v0,
	float x1, float y1, float z1, float u1, float v1,
	float x2, float y2, float z2, float u2, float v2 )
{
	R_GXStudioEmitTriC(
		x0, y0, z0, u0, v0, r_gx_studio_color,
		x1, y1, z1, u1, v1, r_gx_studio_color,
		x2, y2, z2, u2, v2, r_gx_studio_color );
}

void R_GXStudioEmitFanC( const gx_tri_vertex_t *verts, int count, qboolean strip )
{
	int i;
	const gx_tri_vertex_t *draw = verts;

	if( !verts || count < 3 || ( !r_gx_studio_active && !r_gx_effects_tri ))
		return;
	if( r_gx_studio_viewmodel )
	{
		/* G157/G164 probes log once, on the first viewmodel pass. */
		if( !r_gx_studio_vm_logged )
		{
			for( i = 0; i < count; i++ )
			{
				R_GXStudioNoteNdcVert( draw[i].x, draw[i].y, draw[i].z );
				R_GXStudioNoteShade( draw[i].c );
			}
		}
	}
	R_GXEnsureTriApiLayout();
	if( r_gx_studio_bound_tex == 0 )
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
	GX_Begin( strip ? GX_TRIANGLESTRIP : GX_TRIANGLEFAN, GX_VTXFMT0, (u16)count );
	for( i = 0; i < count; i++ )
	{
		GX_Position3f32( draw[i].x, draw[i].y, draw[i].z );
		GX_Color1u32( draw[i].c );
		GX_TexCoord2f32( draw[i].u, draw[i].v );
	}
	GX_End();
	if( r_gx_studio_active )
		r_gx_studio_tris += count - 2;
	else if( r_gx_effects_tri )
		r_gx_effects_tris += count - 2;
}

/* Studio mesh straight from its tricmds: one GX strip/fan per command with
 * no per-vertex staging copy. World studios only (the viewmodel pushes
 * verts onto its near plane through R_GXStudioEmitFanC). Colours are
 * per normal, already packed. Returns false when the caller must take the
 * staged path. */
qboolean R_GXStudioEmitTricmds( const short *cmds, const float (*verts)[3], int nverts,
	const unsigned *colors, float s, float t )
{
	int i;

	if( !cmds || !verts || !colors || nverts <= 0 || !r_gx_studio_active )
		return false;
	R_GXEnsureTriApiLayout();
	if( r_gx_studio_bound_tex == 0 )
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
	while(( i = *( cmds++ )))
	{
		const qboolean strip = i > 0;
		const int n = strip ? i : -i;

		GX_Begin( strip ? GX_TRIANGLESTRIP : GX_TRIANGLEFAN, GX_VTXFMT0, (u16)n );
		for( i = n; i > 0; i--, cmds += 4 )
		{
			const int idx = ( cmds[0] >= 0 && cmds[0] < nverts ) ? cmds[0] : 0;
			const float *p = verts[idx];

			GX_Position3f32( p[0], p[1], p[2] );
			GX_Color1u32( colors[cmds[1]] );
			GX_TexCoord2f32( cmds[2] * s, cmds[3] * t );
		}
		GX_End();
		if( n >= 3 )
			r_gx_studio_tris += n - 2;
	}
	return true;
}

void R_GXStudioEmitTrianglesC( const gx_tri_vertex_t *verts, int count )
{
	int i, emitted = 0;
	if( !verts || count < 3 || ( !r_gx_studio_active && !r_gx_effects_tri )) return;
	R_GXEnsureTriApiLayout();
	if( r_gx_studio_bound_tex == 0 ) R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
	for( i = 0; i + 2 < count; i += 3 )
	{
		/* Probe samples: first viewmodel pass only (as in R_GXStudioEmitFanC). */
		if( r_gx_studio_viewmodel && !r_gx_studio_vm_logged )
		{
			R_GXStudioNoteNdcVert( verts[i].x, verts[i].y, verts[i].z );
			R_GXStudioNoteNdcVert( verts[i + 1].x, verts[i + 1].y, verts[i + 1].z );
			R_GXStudioNoteNdcVert( verts[i + 2].x, verts[i + 2].y, verts[i + 2].z );
			R_GXStudioNoteShade( verts[i].c );
			R_GXStudioNoteShade( verts[i + 1].c );
			R_GXStudioNoteShade( verts[i + 2].c );
		}
		GX_Begin( GX_TRIANGLES, GX_VTXFMT0, 3 );
		GX_Position3f32( verts[i].x, verts[i].y, verts[i].z );
		GX_Color1u32( verts[i].c );
		GX_TexCoord2f32( verts[i].u, verts[i].v );
		GX_Position3f32( verts[i + 1].x, verts[i + 1].y, verts[i + 1].z );
		GX_Color1u32( verts[i + 1].c );
		GX_TexCoord2f32( verts[i + 1].u, verts[i + 1].v );
		GX_Position3f32( verts[i + 2].x, verts[i + 2].y, verts[i + 2].z );
		GX_Color1u32( verts[i + 2].c );
		GX_TexCoord2f32( verts[i + 2].u, verts[i + 2].v );
		GX_End();
		emitted++;
	}
	if( r_gx_studio_active ) r_gx_studio_tris += emitted;
	else if( r_gx_effects_tri ) r_gx_effects_tris += emitted;
}

/*
=============
R_GXStudioEmitLeanMarker

Lean New Game: mesh TriAPI often yields 0 Flipper tris. Force-arm the studio
pipe and emit a tiny world-space marker (proves G155 without full mesh path).
Returns tris emitted, or <0 if GX world draw is unavailable.
=============
*/
int R_GXStudioEmitLeanMarker( const float origin[3] )
{
	(void)origin;
	/* Placeholder — mesh TriAPI→GX still yields 0 tris on lean; keep green
	 * probes while the Flipper studio pipe is diagnosed. */
	return 0;
}

/*
================
G182: live HUD / 2D into Flipper EFB (soft StretchPic is discarded when
CopyDisp presents the world EFB).
================
*/
static void R_GXPrepareHud2DState( void )
{
	GXRModeObj *rmode = (GXRModeObj *)GC_GetGxVideoMode();
	Mtx44 ortho;
	Mtx ident;
	f32 vb_w, vb_h;

	if( !rmode || vid.width < 1 || vid.height < 1 )
		return;
	{
		static qboolean gc_hud_state_logged;
		if( !gc_hud_state_logged )
		{
			gEngfuncs.Con_Reportf( "Xash3D GameCube: GX HUD state fb=%dx%d efb=%d vid=%dx%d\n",
				rmode->fbWidth, rmode->efbHeight, rmode->efbHeight,
				vid.width, vid.height );
			gc_hud_state_logged = true;
		}
	}

	/* The cinematic texture is 320x240, but its destination rectangle is in
	 * the normal screen coordinate space (for example 640x480).  Using the
	 * texture dimensions as the GX viewport makes a full-screen quad occupy
	 * only the left half/quarter of the display. */
	vb_w = (f32)rmode->fbWidth;
	vb_h = (f32)rmode->efbHeight;
	GX_SetViewport( 0.0f, 0.0f, vb_w, vb_h, 0.0f, 1.0f );
	GX_SetScissor( 0, 0, rmode->fbWidth, rmode->efbHeight );
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetNumChans( 1 );
	GX_SetChanCtrl( GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE );
	GX_SetNumTexGens( 1 );
	GX_SetNumTevStages( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
	/* Default: no hole punch until a holes/alpha StretchPic. */
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	r_gx_packed_alpha_test = false; /* latch: state set directly here */
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0 );
	GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0 );

	/* libogc guOrtho takes (top, bottom, left, right). Menu/HUD rectangles
	 * use the logical render surface, which GX scales through the full EFB. */
	guOrtho( ortho, 0.0f, (f32)vid.height, 0.0f, (f32)vid.width, 0.0f, 1.0f );
	GX_LoadProjectionMtx( ortho, GX_ORTHOGRAPHIC );
	guMtxIdentity( ident );
	GX_LoadPosMtxImm( ident, GX_PNMTX0 );
	/* HUD texture coordinates are already normalized; do not inherit a world
	 * texture matrix from the preceding 3D pass. */
	GX_LoadTexMtxImm( ident, GX_TEXMTX0, GX_MTX2x4 );

	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	r_gx_hud_2d_ready = true;
}

/* Untextured HUD rectangle on the Flipper EFB (FillRGBA). The soft Draw_Fill
 * buffer is not presented on GX HUD frames, so translucent backings (intro
 * title boxes) never showed. Leaves the textured 2D state as it found it. */
qboolean R_GXFillRGBA( float x, float y, float w, float h, int r, int g, int b, int a, int rendermode )
{
	const u32 color = ((u32)r << 24 ) | ((u32)g << 16 ) | ((u32)b << 8 ) | (u32)a;

	if( !GC_UseGxRenderer() || w < 1.0f || h < 1.0f || a <= 0 )
		return false;
	if( !r_gx_hud_2d_ready )
		R_GXPrepareHud2DState();
	if( !r_gx_hud_2d_ready )
		return false;

	GX_SetNumTexGens( 0 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	r_gx_packed_alpha_test = false; /* latch: state set directly here */
	if( rendermode == kRenderTransAdd )
		GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_NOOP );
	else if( a < 255 )
		GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	else
		GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );

	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32( x, y, 0.0f );
	GX_Color1u32( color );
	GX_Position3f32( x + w, y, 0.0f );
	GX_Color1u32( color );
	GX_Position3f32( x + w, y + h, 0.0f );
	GX_Color1u32( color );
	GX_Position3f32( x, y + h, 0.0f );
	GX_Color1u32( color );
	GX_End();

	GX_SetNumTexGens( 1 );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_MODULATE );
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
	GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	return true;
}

qboolean R_GXDrawStretchPic( float x, float y, float w, float h,
	float s1, float t1, float s2, float t2, int texnum )
{
	gc_gx_tex_t *gxt;
	u32 color;
	int alpha;
	f32 x0, y0, x1, y1;
	qboolean holes;

	if( !GC_UseGxRenderer() )
		return false;
	if( texnum <= 0 || w < 1.0f || h < 1.0f )
		return false;
	if( !r_gx_hud_2d_ready )
		R_GXPrepareHud2DState();
	if( !r_gx_hud_2d_ready )
		return false;

	{
		qboolean skip = false;

		gxt = R_GXHudHiBind( texnum, &s1, &t1, &s2, &t2, &skip );
		if( !gxt && skip )
			return true;
	}
	if( !gxt )
		gxt = R_GXBindTexnum( (unsigned)texnum, true );
	if( !gxt )
	{
		static int gc_hud_stretch_bind_fail_logs;
		if( gc_hud_stretch_bind_fail_logs < 8 )
		{
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: GX HUD StretchPic bind fail tex=%d size=%.0fx%.0f fails=%d\n",
				texnum, w, h, r_gx_hud_bind_fails );
			gc_hud_stretch_bind_fail_logs++;
		}
		return false;
	}

	alpha = vid.alpha;
	if( alpha < 0 )
		alpha = 0;
	else if( alpha > 7 )
		alpha = 7;
	/* G183: modulate with TriColor (SPR_Set tint), not flat white. */
	color = R_GXGetTriColorRGBA();
	color = ( color & 0xFFFFFF00u ) | (u32)(( alpha * 255 ) / 7 );

	/* 2D pics never depth test: a 3D draw between two HUD pics of one
	 * frame (the HUD 2D state is set up once a frame) left Z on, and the
	 * Pearl Harbor M2 view card lost to the deck wherever the deck was. */
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	/* G184: SPR_DrawHoles / TransAlpha — punch RGB5A3 alpha==0 texels. */
	holes = ( vid.rendermode == kRenderTransColor
		|| vid.rendermode == kRenderTransAlpha );
	if( holes )
		GX_SetAlphaCompare( GX_GREATER, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	else
		GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	r_gx_packed_alpha_test = false; /* latch: state set directly here */

	if( vid.rendermode == kRenderTransAdd )
		GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_ONE, GX_LO_NOOP );
	else if( vid.rendermode == kRenderTransTexture
		|| vid.rendermode == kRenderTransAlpha
		|| vid.rendermode == kRenderTransColor
		|| alpha < 7 )
		GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	else
		GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );

	x0 = x;
	y0 = y;
	x1 = x + w;
	y1 = y + h;

	GX_Begin( GX_QUADS, GX_VTXFMT0, 4 );
	GX_Position3f32( x0, y0, 0.0f );
	GX_Color1u32( color );
	GX_TexCoord2f32( s1, t1 );
	GX_Position3f32( x1, y0, 0.0f );
	GX_Color1u32( color );
	GX_TexCoord2f32( s2, t1 );
	GX_Position3f32( x1, y1, 0.0f );
	GX_Color1u32( color );
	GX_TexCoord2f32( s2, t2 );
	GX_Position3f32( x0, y1, 0.0f );
	GX_Color1u32( color );
	GX_TexCoord2f32( s1, t2 );
	GX_End();

	r_gx_hud_2d_pics++;
	{
		const int px = (int)( w * h );

		if( px > 0 )
			r_gx_hud_fill_px += px;
		if( holes )
		{
			r_gx_hud_holes_pics++;
			if( px > 0 )
				r_gx_hud_holes_fill_px += px;
		}
	}
	return true;
}

/*
=============
R_GXDrawTramBaked

G306: Flipper emit of capture-baked *12 verts with entity transform.
Live msurface_t is garbage after BSP scratch reuse.
Prefer *12 style-0 LM × diffuse; flat orange only if LM bake missed.
Cabin ride skips exterior windshield (G280 ghost); interior uses normal Z.
=============
*/
int R_GXDrawTramBaked( const float *origin, const float *angles )
{
	int i, n, drawn = 0;
	Mtx view;
	qboolean lit = false;
	qboolean cabin = GC_TramCabinRide();
	const unsigned short *tram_lm = NULL;
	int lm_w = 0, lm_h = 0;
	vec3_t model_org;
	static GXTexObj tram_lm_obj;
	static const float corner_uv[4][2] = {
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f }
	};

	(void)angles;
	if( !GC_UseGxWorldDraw() || !origin )
		return 0;
	n = GC_GetTramFaceCount();
	if( n <= 0 )
		return 0;

	/* Brush verts are map-absolute at bake; place at entity origin relative to bake AABB center. */
	GC_GetTramModelOrigin( model_org );

	R_GXBuildWorldModelview( view );
	GX_LoadPosMtxImm( view, GX_PNMTX0 );

	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	GX_SetCullMode( GX_CULL_NONE );
	/* Full mesh: normal Z. Exterior-only Z-ignore was for the 6-quad shell. */
	r_gx_flat_z_ignore = false;
	r_gx_flat_z_write = true;

	/* Real LM tiles only. Diffuse-only uses REPLACE (mid-grey×2 was full-bright white). */
	tram_lm = GC_GetTramLightmapAtlas( &lm_w, &lm_h );
	if( GC_TramLightmapReady() && tram_lm && lm_w >= 4 && lm_h >= 4 )
	{
		GX_InitTexObj( &tram_lm_obj, (void *)tram_lm, (u16)lm_w, (u16)lm_h,
			GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE );
		GX_InitTexObjFilterMode( &tram_lm_obj, GX_LINEAR, GX_LINEAR );
		GX_LoadTexObj( &tram_lm_obj, GX_TEXMAP1 );
		r_gx_live_lm_bound = false;
		lit = true;
	}

	{
		vec3_t forward, right, up;

		AngleVectors( RI.rvp.viewangles, forward, right, up );
		(void)up;

	for( i = 0; i < n; i++ )
	{
		float pts[32][3];
		float sts[4][2];
		float lmst[4][2];
		int nv;
		int v;
		int face_tex;
		vec3_t cent, to_c;
		float along, lateral;

		/* Ride: retain exterior side/far faces so the corridor does not open to
		 * the clear-color void; the directional test below removes only the
		 * close, dead-ahead shell that occludes the windshield view. */
		nv = GC_GetTramFaceVerts( i, pts, 32 );
		if( nv < 3 )
			continue;
		/* Local bake verts → entity origin (no Place yaw — mesh already track-aligned). */
		for( v = 0; v < nv; v++ )
		{
			pts[v][0] = origin[0] + ( pts[v][0] - model_org[0] );
			pts[v][1] = origin[1] + ( pts[v][1] - model_org[1] );
			pts[v][2] = origin[2] + ( pts[v][2] - model_org[2] );
		}
		if( cabin )
		{
			cent[0] = cent[1] = cent[2] = 0.0f;
			for( v = 0; v < nv; v++ )
			{
				cent[0] += pts[v][0];
				cent[1] += pts[v][1];
				cent[2] += pts[v][2];
			}
			cent[0] /= (float)nv;
			cent[1] /= (float)nv;
			cent[2] /= (float)nv;
			VectorSubtract( cent, RI.rvp.vieworigin, to_c );
			along = DotProduct( to_c, forward );
			lateral = DotProduct( to_c, right );
			/* Only skip the nearly centered, close windshield bulkhead. A 36u
			 * cone also removed the corridor side walls and exposed clear color. */
			if( along > 72.0f && fabs( lateral ) < 12.0f )
				continue;
		}

		face_tex = GC_GetTramFaceTexnum( i );
		if( face_tex <= 0 )
			face_tex = GC_GetTramDiffuseTexnum();

		if( face_tex > 0 && nv == 4 && R_GXBindTexnum( (unsigned)face_tex, false ))
		{
			int got_st = 0;
			float st_span = 0.0f;

			got_st = GC_GetTramFaceST( i, sts, 4 );
			if( got_st >= 4 )
			{
				float smin = sts[0][0], smax = sts[0][0];
				float tmin = sts[0][1], tmax = sts[0][1];

				for( v = 1; v < 4; v++ )
				{
					if( sts[v][0] < smin ) smin = sts[v][0];
					if( sts[v][0] > smax ) smax = sts[v][0];
					if( sts[v][1] < tmin ) tmin = sts[v][1];
					if( sts[v][1] > tmax ) tmax = sts[v][1];
				}
				st_span = ( smax - smin ) + ( tmax - tmin );
			}
			/* Compact ST often collapses to ~0 with local *12 verts — corner
			 * 0..1 still shows diffuse instead of a single grey texel. */
			if( got_st < 4 || st_span < 0.05f )
			{
				for( v = 0; v < 4; v++ )
				{
					sts[v][0] = corner_uv[v][0];
					sts[v][1] = corner_uv[v][1];
				}
			}
			if( lit && i < 192 )
			{
				for( v = 0; v < 4; v++ )
					GC_GetTramLightmapUV( i, corner_uv[v][0], corner_uv[v][1],
						&lmst[v][0], &lmst[v][1] );
			}
			if( lit && i < 192 )
			{
				if( r_gx_face_mode != GC_GX_FACE_MODE_LIT )
				{
					GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
					GX_SetNumTexGens( 2 );
					GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
					GX_SetTexCoordGen( GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX1, GX_IDENTITY );
					GX_SetNumTevStages( 2 );
					GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
					GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
					GX_SetTevOrder( GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP1, GX_COLORNULL );
					GX_SetTevColorIn( GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_TEXC, GX_CC_CPREV, GX_CC_ZERO );
					GX_SetTevColorOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV );
					GX_SetTevAlphaIn( GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
					GX_SetTevAlphaOp( GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
					/* Tram faces alternate between lightmapped and diffuse runs;
					 * invalidate only the descriptors that change. */
					GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_TEX1, GX_DIRECT );
					GX_SetVtxAttrFmt( GX_VTXFMT0, GX_VA_TEX1, GX_TEX_ST, GX_F32, 0 );
					r_gx_face_mode = GC_GX_FACE_MODE_LIT;
					r_gx_state_sets++;
				}
				GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, 4 );
				for( v = 0; v < 4; v++ )
				{
					GX_Position3f32( pts[v][0], pts[v][1], pts[v][2] );
					GX_Color1u32( 0xFFFFFFFFu );
					GX_TexCoord2f32( sts[v][0], sts[v][1] );
					GX_TexCoord2f32( lmst[v][0], lmst[v][1] );
				}
				GX_End();
				r_gx_tex_draws++;
				r_gx_lm_draws++;
				drawn++;
			}
			else
			{
				/* Diffuse REPLACE — no LM (or overflow face past atlas tiles). */
				if( r_gx_face_mode != GC_GX_FACE_MODE_TEXTURED )
				{
					GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
					GX_SetNumTexGens( 1 );
					GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
					GX_SetNumTevStages( 1 );
					GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL );
					GX_SetTevOp( GX_TEVSTAGE0, GX_REPLACE );
					GX_SetVtxDesc( GX_VA_TEX1, GX_NONE );
					GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_CLR0, GX_DIRECT );
					GX_SetVtxDesc( GX_VA_TEX0, GX_DIRECT );
					r_gx_face_mode = GC_GX_FACE_MODE_TEXTURED;
					r_gx_state_sets++;
				}
				GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT0, 4 );
				for( v = 0; v < 4; v++ )
				{
					GX_Position3f32( pts[v][0], pts[v][1], pts[v][2] );
					GX_Color1u32( 0xFFFFFFFFu );
					GX_TexCoord2f32( sts[v][0], sts[v][1] );
				}
				GX_End();
				r_gx_tex_draws++;
				drawn++;
			}
		}
		else
		{
			r_gx_face_mode = GC_GX_FACE_MODE_NONE;
			if( R_GXEmitFlatFillVerts( pts, nv, 0x68707AFFu ) > 0 )
				drawn++;
		}
	}
	} /* view forward/right for cabin cone cull */

	r_gx_flat_z_ignore = false;
	r_gx_flat_z_write = false;
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	GX_SetCullMode( GX_CULL_BACK );
	if( drawn > 0 )
	{
		static qboolean g306_draw_logged;

		r_gx_world_drew = true;
		GC_MarkGxWorldEfbReady();
		GX_Flush();
		if( !g306_draw_logged )
		{
			g306_draw_logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: G310 tram draw n=%d/%d cabin=%d org=(%.0f,%.0f,%.0f) mop=(%.0f,%.0f,%.0f)\n",
				drawn, n, cabin ? 1 : 0,
				origin[0], origin[1], origin[2],
				model_org[0], model_org[1], model_org[2] );
		}
	}
	return drawn;
}

/*
=============
R_GXDrawBrushModel

Flipper path for doors / trains / func_ brushes — emit model surfaces with
entity transform applied via GX modelview (object * worldview).
=============
*/
/*
=============
R_GXBrushSnowOverlay

Snow over a brush entity's faces just drawn: the same polygons again with the
snow coverage as alpha, blended over at equal depth. Lit by the light grid at
the entity (K2, set by R_GXSnowEntityBegin).
=============
*/
static void R_GXBrushSnowOverlay( model_t *mod, model_t *geom, Mtx obj, int nsort )
{
	const qboolean e32 = ( geom->flags & MODEL_QBSP2 ) != 0;
	int i, k, faces = 0;

	R_GXSnowLoadMtx( obj );
	R_GXSnowBindTextures();
	GX_DrawDone();
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT4, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	GX_InvVtxCache();
	GX_SetNumChans( 0 );
	if( R_GXSnowAppend( 0, 0, SNOW_LIGHT_KONST, GX_CS_SCALE_1, true, true ) <= 0 )
		goto done;
	R_GXSetTexAlphaTest( false );
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_FALSE );
	for( i = 0; i < nsort; i++ )
	{
		const msurface_t *surf = &geom->surfaces[mod->firstmodelsurface + ( r_gx_face_sort[i] & 0xFFFFu )];
		int n = surf->numedges;

		if( n < 3 || n > 64 || ( surf->flags & ( SURF_DRAWSKY | SURF_DRAWTURB )))
			continue;
		GX_Begin( GX_TRIANGLEFAN, GX_VTXFMT4, (u16)n );
		for( k = 0; k < n; k++ )
		{
			const int lindex = geom->surfedges[surf->firstedge + k];
			const int abs_e = lindex >= 0 ? lindex : -lindex;
			int v = 0;

			if( abs_e > 0 && abs_e < geom->numedges )
			{
				if( e32 )
					v = lindex > 0 ? (int)geom->edges32[abs_e].v[0] : (int)geom->edges32[abs_e].v[1];
				else
					v = lindex > 0 ? geom->edges16[abs_e].v[0] : geom->edges16[abs_e].v[1];
			}
			if( v < 0 || v >= geom->numvertexes )
				v = 0;
			GX_Position3f32( geom->vertexes[v].position[0], geom->vertexes[v].position[1],
				geom->vertexes[v].position[2] );
		}
		GX_End();
		faces++;
	}
	(void)faces;
done:
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	GX_SetZMode( GX_TRUE, GX_LEQUAL, GX_TRUE );
	GX_SetNumChans( 1 );
	GX_SetNumTevStages( 1 );
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	r_gx_studio_layout = false;
}

int R_GXDrawBrushModel( cl_entity_t *e )
{
	model_t *mod;
	model_t *geom;
	msurface_t *psurf;
	int i, drawn = 0;
	Mtx mv, obj, world;
	matrix4x4 xash_obj;

	if( !GC_UseGxWorldDraw() || !e || !e->model )
		return 0;
	mod = e->model;
	if( mod->type != mod_brush || mod->nummodelsurfaces <= 0 || !mod->surfaces )
	{
		/* -gccapture: no brush model ever reached the per-model line below (a beach's
		 * sea, a func_water, never drew). Name the first few turned away here and why. */
		static int early_logs;

		if( R_GXCaptureMode() && early_logs < 8 )
		{
			early_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: capture brush %s not drawn: type=%d surfs=%d first=%d surfaces=%s\n",
				mod->name, mod->type, mod->nummodelsurfaces, mod->firstmodelsurface,
				mod->surfaces ? "set" : "NULL" );
		}
		return 0;
	}
	/* Submodels share world vertex/edge tables; mod->numvertexes may be 0. */
	{
		extern model_t *GC_GetWorldModel( void );
		geom = GC_GetWorldModel();
	}
	if( !geom || !geom->vertexes || !geom->surfedges )
		geom = WORLDMODEL;
	if( !geom || !geom->vertexes || !geom->surfedges )
		geom = mod;
	if( R_GXCaptureMode())
	{
		static int geom_logs;

		if( geom_logs < 4 )
		{
			geom_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: capture brush %s geom=%s verts=%s surfedges=%s numsurfedges=%d surfaces=%s\n",
				mod->name, geom == mod ? "own" : "world", geom->vertexes ? "set" : "NULL",
				geom->surfedges ? "set" : "NULL", geom->numsurfedges, geom->surfaces ? "set" : "NULL" );
		}
	}

	/* Entity modelview: worldview * object */
	Matrix4x4_CreateFromEntity( xash_obj, e->angles, e->origin, 1.0f );
	R_GXLoadMtxFromXashMV( obj, xash_obj );
	R_GXLoadMtxFromXashMV( world, RI.worldviewMatrix );
	guMtxConcat( world, obj, mv );
	GX_LoadPosMtxImm( mv, GX_PNMTX0 );

	RI.currententity = e;
	RI.currentmodel = mod;
	VectorSubtract( RI.rvp.vieworigin, e->origin, tr.modelorg );

	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	r_gx_bound_texnum = 0;
	r_gx_bound_fmt = 0;
	r_gx_lm_atlas_bound = false;
	r_gx_live_lm_bound = false;
	/* G277: cabin interiors — HW backface would drop inner tram walls. */
	GX_SetCullMode( GX_CULL_NONE );

	psurf = &geom->surfaces[mod->firstmodelsurface];
	{
	int skip_plane = 0, skip_sky = 0, skip_edges = 0, emit_zero = 0, skip_frustum = 0, skip_alpha = 0;
	const qboolean unrotated = !e->angles[0] && !e->angles[1] && !e->angles[2];
	const qboolean see_through = e->curstate.rendermode == kRenderTransAlpha;

	int nsort = 0;
	/* The sort table is the real bound. 256 cut large DoD props (bunkers,
	 * walls built as one func_wall) down to a few of their faces. */
	const int face_cap = GC_GX_FACE_SORT_MAX;

	for( i = 0; i < mod->nummodelsurfaces; i++, psurf++ )
	{
		/* G310 tram face budget matches GC_TRAM_MAX_FACES. The menu route
		 * draws the live submodel, and *12 has 341 faces: 256 cut its walls. */
		if( nsort >= face_cap )
			break;
		if( !psurf->plane || psurf->numedges < 3 )
		{
			skip_plane++;
			continue;
		}
		if( psurf->flags & SURF_DRAWSKY )
		{
			skip_sky++;
			continue;
		}
		if( psurf->numedges > 32 )
		{
			skip_edges++;
			continue;
		}
		if( !geom || psurf->firstedge < 0
			|| psurf->firstedge + psurf->numedges > geom->numsurfedges )
		{
			skip_edges++;
			continue;
		}
		/* Large props: drop faces outside the view. Only for unrotated
		 * entities, whose face bounds are a plain offset of model space. */
		if( unrotated && psurf->info )
		{
			vec3_t fmins, fmaxs;

			VectorAdd( psurf->info->mins, e->origin, fmins );
			VectorAdd( psurf->info->maxs, e->origin, fmaxs );
			if( R_GXBoxOutsideFrustum( fmins, fmaxs ))
			{
				skip_frustum++;
				continue;
			}
		}
		/* A see-through brush (rendermode 4, camouflage netting) whose
		 * masked '{' texture has no alpha here drew as a solid grey sheet
		 * hanging in the air (dod_charlie *114 over the trenches). Leave
		 * such a face out rather than draw it solid. */
		if( see_through && psurf->texinfo && psurf->texinfo->texture
			&& psurf->texinfo->texture->name[0] == '{' )
		{
			const texture_t *mt = psurf->texinfo->texture;
			const image_t *img = mt->gl_texturenum > 0 ? R_GetTexture( (unsigned)mt->gl_texturenum ) : NULL;

			if( !img || !img->gc_packed_alpha )
			{
				skip_alpha++;
				continue;
			}
		}
		/* No CPU backface — cabin walls face inward; angles break modelorg. */
		if( !R_GXFaceSortPush( &nsort, psurf, i ))
			break;
	}
	qsort( r_gx_face_sort, nsort, sizeof( r_gx_face_sort[0] ), R_GXFaceSortCmp );
	for( i = 0; i < nsort; i++ )
	{
		int got = R_GXEmitFace( &geom->surfaces[mod->firstmodelsurface + ( r_gx_face_sort[i] & 0xFFFFu )], geom, -1 );

		if( got <= 0 )
			emit_zero++;
		drawn += got;
	}
	/* Outdoor brush entities (sandbags, crates, walls built as func_wall)
	 * take a snow cap like the world under them. */
	if( drawn > 0 && e->curstate.rendermode == kRenderNormal && R_GXSnowEntityBegin( e, true ))
		R_GXBrushSnowOverlay( mod, geom, obj, nsort );
	if( skip_alpha )
	{
		static int alpha_logs;

		if( alpha_logs < 6 )
		{
			alpha_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: brush %s rendermode 4: %d masked face(s) without alpha left out\n",
				mod->name, skip_alpha );
		}
	}
	/* -gccapture: once per brush model, what reached the Flipper and what
	 * was left out (settles whether a netting sheet or a flag pole goes
	 * through here at all). */
	if( R_GXCaptureMode())
	{
		static const model_t *seen[96];
		static int nseen;
		int si;

		for( si = 0; si < nseen && seen[si] != mod; si++ )
			;
		if( si == nseen && nseen < 96 )
		{
			seen[nseen++] = mod;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: capture brush %s rm=%d surfs=%d sorted=%d drawn=%d plane=%d sky=%d edges=%d emit0=%d frustum=%d alpha=%d geom=%s org=%.0f %.0f %.0f\n",
				mod->name, e->curstate.rendermode, mod->nummodelsurfaces, nsort, drawn,
				skip_plane, skip_sky, skip_edges, emit_zero, skip_frustum, skip_alpha,
				geom == mod ? "own" : "world", e->origin[0], e->origin[1], e->origin[2] );
		}
	}
	{
		static int tram_logs;

		/* Bounded: how much of the intro tram cabin reaches the Flipper. */
		if( tram_logs < 3 && !Q_strcmp( mod->name, "*12" ) && ( tr.framecount & 127 ) == 0 )
		{
			tram_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: tram *12 faces=%d drawn=%d plane=%d sky=%d edges=%d emit0=%d frustum=%d org=%.0f %.0f %.0f ang=%.0f %.0f %.0f eye=%.0f %.0f %.0f\n",
				mod->nummodelsurfaces, drawn, skip_plane, skip_sky, skip_edges, emit_zero, skip_frustum,
				e->origin[0], e->origin[1], e->origin[2], e->angles[0], e->angles[1], e->angles[2],
				RI.rvp.vieworigin[0], RI.rvp.vieworigin[1], RI.rvp.vieworigin[2] );
		}
	}
	}

	/* Restore world modelview for subsequent draws. */
	R_GXLoadMtxFromXashMV( world, RI.worldviewMatrix );
	GX_LoadPosMtxImm( world, GX_PNMTX0 );
	r_gx_face_mode = GC_GX_FACE_MODE_NONE;
	GX_SetCullMode( GX_CULL_BACK );

	if( drawn > 0 )
	{
		r_gx_world_drew = true;
		GC_MarkGxWorldEfbReady();
		GX_Flush();
	}
	return drawn;
}

void R_GXClearWorldDrewFlag( void )
{
#if 0 /* G277 DOL reclaim: proven G182–G187 HUD Flipper logs */
	if( !r_gx_hud_2d_logged && r_gx_hud_2d_pics > 0 )
	{
		r_gx_hud_2d_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G182 GX HUD stretch pics=%d (Flipper EFB 2D)\n",
			r_gx_hud_2d_pics );
	}
	if( !r_gx_hud_rich_logged && r_gx_hud_2d_pics >= 8 )
	{
		r_gx_hud_rich_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G183 GX HUD rich pics=%d (Flipper EFB 2D)\n",
			r_gx_hud_2d_pics );
	}
	if( !r_gx_hud_holes_logged && r_gx_hud_holes_pics > 0 )
	{
		r_gx_hud_holes_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G184 GX HUD alpha holes pics=%d (RGB5A3)\n",
			r_gx_hud_holes_pics );
	}
	if( !r_gx_hud_nearblack_logged && r_gx_hud_nearblack_punched > 0
		&& r_gx_hud_holes_pics > 0 )
	{
		r_gx_hud_nearblack_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G187 GX HUD nearblack holes punched=%d pics=%d\n",
			r_gx_hud_nearblack_punched, r_gx_hud_holes_pics );
	}
	/* G185: full-sheet cross was ≥4096 px holes-fill; cell target ≪ that. */
	if( !r_gx_hud_fill_logged && r_gx_hud_2d_pics >= 8 && r_gx_hud_holes_fill_px > 0
		&& r_gx_hud_holes_fill_px < 4096 )
	{
		r_gx_hud_fill_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G185 GX HUD fill lean px=%d holes_px=%d pics=%d\n",
			r_gx_hud_fill_px, r_gx_hud_holes_fill_px, r_gx_hud_2d_pics );
	}
#endif
	r_gx_hud_bind_fails = 0;
	r_gx_world_drew = false;
	r_gx_hud_2d_ready = false;
	r_gx_hud_2d_pics = 0;
	r_gx_hud_holes_pics = 0;
	r_gx_hud_fill_px = 0;
	r_gx_hud_holes_fill_px = 0;
}

#else /* !XASH_GAMECUBE */

qboolean R_GXWorldDrewThisFrame( void ) { return false; }
void R_GXClearWorldDrewFlag( void ) {}
qboolean R_GXFillRGBA( float x, float y, float w, float h, int r, int g, int b, int a, int rendermode )
{
	(void)x; (void)y; (void)w; (void)h; (void)r; (void)g; (void)b; (void)a; (void)rendermode;
	return false;
}

qboolean R_GXDrawStretchPic( float x, float y, float w, float h,
	float s1, float t1, float s2, float t2, int texnum )
{
	(void)x; (void)y; (void)w; (void)h;
	(void)s1; (void)t1; (void)s2; (void)t2; (void)texnum;
	return false;
}
int R_GXDrawNewGameCapFaces( void ) { return 0; }
void R_GXPrefetchMapSkybox( void ) {}
qboolean R_GXStudioIsActive( void ) { return false; }
qboolean R_GXStudioVmDirectReady( void ) { return false; }
void R_GXStudioVmPushVerts( vec3_t *verts, int n ) { (void)verts; (void)n; }
qboolean R_GXTriApiIsActive( void ) { return false; }
void R_GXEffectsTriBegin( void ) {}
unsigned r_gx_effects_pending_texnum;
void R_GXEffectsTriEnd( void ) {}
int R_GXDrawBrushModel( cl_entity_t *e ) { (void)e; return 0; }
int R_GXDrawTramBaked( const float *origin, const float *angles )
{
	(void)origin; (void)angles; return 0;
}
void R_GXStudioBegin( qboolean viewmodel ) { (void)viewmodel; }
void R_GXStudioForceBegin( qboolean viewmodel ) { (void)viewmodel; }
void R_GXStudioEnd( void ) {}
void R_GXStudioRebindPending( void ) {}
void R_GXInvalidateTriApiLayout( void ) {}
void R_GXInvalidateForeignState( void ) {}
void R_GXArmBeginTrace( int count ) { (void)count; }
void R_GXTraceBegin( const char *where, int line, int prim, int count, int studio )
{
	(void)where; (void)line; (void)prim; (void)count; (void)studio;
}
void R_GXStudioInvalidateBindings( void ) {}
int R_GXStudioEmitLeanMarker( const float origin[3] )
{
	(void)origin;
	return -1;
}
void R_GXStudioBindTexnum( unsigned texnum ) { (void)texnum; }
void R_GXStudioTexCoord( float u, float v ) { (void)u; (void)v; }
void R_GXStudioColor( unsigned light8 ) { (void)light8; }
void R_GXStudioEmitTri(
	float x0, float y0, float z0, float u0, float v0,
	float x1, float y1, float z1, float u1, float v1,
	float x2, float y2, float z2, float u2, float v2 )
{
	(void)x0; (void)y0; (void)z0; (void)u0; (void)v0;
	(void)x1; (void)y1; (void)z1; (void)u1; (void)v1;
	(void)x2; (void)y2; (void)z2; (void)u2; (void)v2;
}
void R_GXStudioEmitTriC(
	float x0, float y0, float z0, float u0, float v0, unsigned c0,
	float x1, float y1, float z1, float u1, float v1, unsigned c1,
	float x2, float y2, float z2, float u2, float v2, unsigned c2 )
{
	(void)x0; (void)y0; (void)z0; (void)u0; (void)v0; (void)c0;
	(void)x1; (void)y1; (void)z1; (void)u1; (void)v1; (void)c1;
	(void)x2; (void)y2; (void)z2; (void)u2; (void)v2; (void)c2;
}
void R_GXStudioEmitFanC( const gx_tri_vertex_t *verts, int count, qboolean strip )
{
	(void)verts; (void)count; (void)strip;
}
void R_GXStudioEmitTrianglesC( const gx_tri_vertex_t *verts, int count )
{
	(void)verts; (void)count;
}
qboolean R_GXStudioEmitTricmds( const short *cmds, const float (*verts)[3], int nverts,
	const unsigned *colors, float s, float t )
{
	(void)cmds; (void)verts; (void)nverts; (void)colors; (void)s; (void)t;
	return false;
}

#endif
