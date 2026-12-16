/*
r_gx_dof.c - Flipper lens depth of field and distance haze for film shots

A long lens at soldier height is what makes a battle read as filmed rather
than surveyed: the man in focus is sharp, the field behind him goes soft,
and the far tree line sinks into haze. Both depend on depth, which a grade
applied to the finished video cannot see, so they are done here, on the
GameCube, every frame.

Depth of field (cine_focus / cine_blur, set by the playing shot, cl_cine.c):

  1. The finished EFB (rows 8..h-8) is copied once through the copy unit's
     2x box filter into a half-res RGB565 texture. 320 x 232 x 2 = 145 KiB,
     borrowed from the idle soft Z scratch like the bloom: no heap, no BSS.
  2. A thin lens gives the blur circle of something at distance d, focused
     at s, as  c(d) = K |1 - s/d|,  K being the circle at infinity (blur=).
     So the distance at which the circle reaches c is s / (1 - c/K) behind
     the focus and s / (1 + c/K) in front of it.
  3. For a few circles in turn, one fullscreen quad is drawn at that
     distance's depth with the Z test (no Z write): behind the focus the
     quad passes only where the scene is farther (GX_LESS), in front only
     where it is nearer (GX_GREATER). Each quad samples the copy with an
     8-tap ring the size of its circle and is blended over what is there,
     so the blur grows with distance in steps a few pixels apart. Early Z
     rejects every pixel a layer does not cover before the TEV runs.

  Autofocus (focus=0): the distance the engine traces from the lens through
  the middle of the frame (cine_autofocus, cl_cine.c), or failing that the
  depth read back with GX_PeekZ (which Dolphin does not return), eased in
  dioptres like a focus puller following an actor.

Distance haze (r_haze "start end r g b", "" = off): Flipper's linear fog
over the whole solid scene, the world, the brush entities and the soldiers
alike, so the far end of a field goes grey-blue the way air does. It takes
the place of the fixed Lost Coast fog the world DL arms on maps without a
far plane, and stops before the sprites and particles (an additive muzzle
flash or fireball must not be pushed toward the haze colour).
*/

#include "r_local.h"

#if XASH_GAMECUBE

#include <gccore.h>
#include <ogc/gx.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

extern void *R_GcmapBorrowSoftZ( unsigned offset, unsigned bytes );
extern void R_GXBloomNoteBufferUsed( void );
extern float R_GXMapFarplane( void );

/* EFB rows left out at the top and the bottom: the copy then fits the
 * borrowed buffer, and the frame stamp's row stays as drawn. A film is cut
 * to 16:9 (60 rows off each edge) or 9:16 (columns), so they never show. */
#define DOF_EDGE	8
#define DOF_ZNEAR	4.0f	/* R_GXBuildWorldProjection */
#define DOF_TAPS	8
#define DOF_MAX_FAR	5
#define DOF_MAX_NEAR	4

static CVAR_DEFINE_AUTO( r_dof, "1", 0, "GameCube: depth of field while a film shot sets a lens (0 = never)" );
static CVAR_DEFINE_AUTO( r_dof_debug, "0", 0, "GameCube: tint depth-of-field layers (1) / log focus every 30 frames (2)" );
static CVAR_DEFINE_AUTO( r_haze, "", 0, "GameCube: distance haze \"start end r g b\" in units and 0..255 (\"\" = off)" );

static cvar_t *dof_focus_cv, *dof_blur_cv, *dof_auto_cv;
static GXTexObj dof_tex;
static float dof_af_dioptre;	/* autofocus, eased; 0 = not yet measured */
static double dof_af_time;
static int dof_frames;

void R_GXDofInit( void )
{
	gEngfuncs.Cvar_RegisterVariable( &r_dof );
	gEngfuncs.Cvar_RegisterVariable( &r_dof_debug );
	gEngfuncs.Cvar_RegisterVariable( &r_haze );
}

static float R_GXDofFar( void )
{
	return Q_max( 256.0f, RI.farClip > 1.0f ? RI.farClip : 4096.0f );
}

/* Window depth (0..1, the world's viewport range) of a point d units ahead. */
static float R_GXDofDepth( float d, float zfar )
{
	float z;

	if( d <= DOF_ZNEAR )
		return 0.0f;
	z = ( zfar / ( zfar - DOF_ZNEAR )) * ( 1.0f - DOF_ZNEAR / d );
	return z > 0.999995f ? 0.999995f : z;
}

/* The depth under the middle of the frame, in units; 0 when unreadable. */
static float R_GXDofMeasureFocus( u16 efb_w, u16 efb_h, float zfar )
{
	float d[9];
	int i, j, n = 0;

	GX_DrawDone();
	for( j = -1; j <= 1; j++ )
	{
		for( i = -1; i <= 1; i++ )
		{
			u32 z = 0;
			float D;

			GX_PeekZ( (u16)( efb_w / 2 + i * ( efb_w / 14 )), (u16)( efb_h / 2 + j * ( efb_h / 14 )), &z );
			D = (float)( z & 0xffffffu ) * ( 1.0f / 16777215.0f );
			/* 0 = Dolphin skipping CPU EFB access; at the far plane = sky */
			if( D <= 0.0f || D >= 0.9999f )
				continue;
			d[n++] = DOF_ZNEAR / ( 1.0f - D * ( zfar - DOF_ZNEAR ) / zfar );
		}
	}
	if( !n )
		return 0.0f;
	/* median */
	for( i = 1; i < n; i++ )
	{
		const float v = d[i];

		for( j = i - 1; j >= 0 && d[j] > v; j-- )
			d[j + 1] = d[j];
		d[j + 1] = v;
	}
	return d[n / 2];
}

/* One layer: quad at depth z, ring of taps radius r half-res texels. */
static void R_GXDofLayer( float z, qboolean behind, float r, u16 bw, u16 bh, f32 x0, f32 y0, f32 x1, f32 y1, u8 alpha, GXColor dbg )
{
	static const f32 corner[4][2] = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	f32 off[DOF_TAPS][2];
	GXColor k0 = { 0, 0, 0, 0 };
	int i, c;

	if( r < 0.5f )
		r = 0.5f;
	for( i = 0; i < DOF_TAPS; i++ )
	{
		const f32 a = (f32)i * ( 2.0f * (f32)M_PI_F / DOF_TAPS ) + 0.3927f;
		const f32 rr = ( i & 1 ) ? r * 0.55f : r;	/* fill the disc, not only its rim */

		off[i][0] = cosf( a ) * rr / (f32)bw;
		off[i][1] = sinf( a ) * rr / (f32)bh;
	}
	k0.a = alpha;
	GX_SetTevKColor( GX_KCOLOR0, k0 );
	GX_SetZMode( GX_TRUE, behind ? GX_LESS : GX_GREATER, GX_FALSE );
	if( dbg.a )
		GX_SetTevColor( GX_TEVREG1, dbg );
	GX_Begin( GX_QUADS, GX_VTXFMT7, 4 );
	for( c = 0; c < 4; c++ )
	{
		GX_Position3f32( x0 + corner[c][0] * ( x1 - x0 ), y0 + corner[c][1] * ( y1 - y0 ), -z );
		for( i = 0; i < DOF_TAPS; i++ )
			GX_TexCoord2f32( corner[c][0] + off[i][0], corner[c][1] + off[i][1] );
	}
	GX_End();
}

/*
Depth of field over the finished 3D frame, before bloom and the HUD.
Leaves GX in a 2D state the caller resets, like R_GXBloomApply.
*/
qboolean R_GXDofApply( void *rmode_ptr )
{
	/* running average: tap i is lerped in at 1/(i+1), to the nearest 1/8 */
	static const u8 wsel[DOF_TAPS] = { GX_TEV_KCSEL_1, GX_TEV_KCSEL_1_2, GX_TEV_KCSEL_3_8, GX_TEV_KCSEL_1_4,
		GX_TEV_KCSEL_1_4, GX_TEV_KCSEL_1_8, GX_TEV_KCSEL_1_8, GX_TEV_KCSEL_1_8 };
	static const float far_frac[DOF_MAX_FAR] = { 0.10f, 0.22f, 0.38f, 0.58f, 0.82f };
	static const float near_frac[DOF_MAX_NEAR] = { 0.12f, 0.30f, 0.60f, 1.00f };
	GXRModeObj *rmode = (GXRModeObj *)rmode_ptr;
	const float zfar = R_GXDofFar();
	float blur, focus, dt;
	u16 efb_w, efb_h, rows, bw, bh;
	u8 *buf;
	Mtx44 ortho;
	Mtx ident;
	f32 y0, y1;
	int i, layers = 0;
	const GXColor nodbg = { 0, 0, 0, 0 };

	if( !rmode || r_dof.value == 0.0f )
		return false;
	if( !dof_blur_cv )
	{
		dof_blur_cv = gEngfuncs.pfnGetCvarPointer( "cine_blur" );
		dof_focus_cv = gEngfuncs.pfnGetCvarPointer( "cine_focus" );
		dof_auto_cv = gEngfuncs.pfnGetCvarPointer( "cine_autofocus" );
		if( !dof_blur_cv || !dof_focus_cv )
			return false;
	}
	blur = dof_blur_cv->value;
	if( blur < 0.5f )
	{
		dof_af_dioptre = 0.0f;	/* the next shot measures afresh */
		return false;
	}
	if( blur > 64.0f )
		blur = 64.0f;
	efb_w = rmode->fbWidth & ~15u;
	efb_h = rmode->efbHeight & ~7u;
	rows = ( efb_h - 2 * DOF_EDGE ) & ~7u;
	bw = efb_w / 2;
	bh = rows / 2;
	if( !bw || !bh )
		return false;
	buf = (u8 *)R_GcmapBorrowSoftZ( 0, (u32)bw * bh * 2 );
	if( !buf )
		return false;

	/* focus */
	focus = dof_focus_cv->value;
	{
		const double now = gp_cl ? gp_cl->time : 0.0;

		dt = (float)( now - dof_af_time );
		dof_af_time = now;
		if( dt < 0.0f || dt > 0.25f )
			dt = 0.25f;
	}
	if( focus <= 0.0f )
	{
		/* the engine's traces from the lens (cl_cine.c); the depth readback
		 * only when they hit nothing, since Dolphin returns no Z to the CPU */
		const float m = dof_auto_cv && dof_auto_cv->value > 0.0f ? dof_auto_cv->value
			: R_GXDofMeasureFocus( efb_w, efb_h, zfar );

		if( m > 0.0f )
		{
			const float goal = 1.0f / m;

			if( dof_af_dioptre <= 0.0f )
				dof_af_dioptre = goal;
			else
			{
				float k = dt * 5.0f;	/* about 0.2 s to settle, like a puller on the ring */

				if( k > 1.0f ) k = 1.0f;
				dof_af_dioptre += ( goal - dof_af_dioptre ) * k;
			}
		}
		if( dof_af_dioptre <= 0.0f )
			return false;	/* nothing measured yet: no guess */
		focus = 1.0f / dof_af_dioptre;
	}
	else
		dof_af_dioptre = 1.0f / focus;
	if( focus < DOF_ZNEAR * 2.0f )
		focus = DOF_ZNEAR * 2.0f;

	/* 1) EFB -> half-res RGB565 */
	GX_SetTexCopySrc( 0, DOF_EDGE, efb_w, rows );
	GX_SetTexCopyDst( bw, bh, GX_TF_RGB565, GX_TRUE );
	DCInvalidateRange( buf, (u32)bw * bh * 2 );
	GX_CopyTex( buf, GX_FALSE );
	GX_PixModeSync();
	R_GXBloomNoteBufferUsed();
	GX_InitTexObj( &dof_tex, buf, bw, bh, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE );
	GX_InitTexObjLOD( &dof_tex, GX_LINEAR, GX_LINEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1 );
	GX_InvalidateTexAll();
	GX_LoadTexObj( &dof_tex, GX_TEXMAP0 );

	/* 2) 2D pipe over the EFB; Z in the world's 0..1 range */
	GX_SetViewport( 0.0f, 0.0f, (f32)rmode->fbWidth, (f32)rmode->efbHeight, 0.0f, 1.0f );
	GX_SetScissor( 0, 0, rmode->fbWidth, rmode->efbHeight );
	guOrtho( ortho, 0.0f, (f32)efb_h, 0.0f, (f32)efb_w, 0.0f, 1.0f );
	GX_LoadProjectionMtx( ortho, GX_ORTHOGRAPHIC );
	guMtxIdentity( ident );
	GX_LoadPosMtxImm( ident, GX_PNMTX0 );
	GX_SetCurrentMtx( GX_PNMTX0 );
	{
		const GXColor none = { 0, 0, 0, 0 };

		GX_SetFog( GX_FOG_NONE, 0.0f, 1.0f, 0.1f, 1.0f, none );
	}
	GX_SetZCompLoc( GX_TRUE );	/* early Z: an uncovered pixel never reaches the TEV */
	GX_SetCullMode( GX_CULL_NONE );
	GX_SetColorUpdate( GX_TRUE );
	GX_SetAlphaCompare( GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0 );
	GX_SetBlendMode( GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP );
	GX_SetNumChans( 0 );
	GX_SetNumIndStages( 0 );
	GX_SetNumTexGens( DOF_TAPS );
	GX_SetNumTevStages( r_dof_debug.value == 1.0f ? DOF_TAPS + 1 : DOF_TAPS );
	for( i = 0; i < DOF_TAPS; i++ )
	{
		const u8 st = (u8)( GX_TEVSTAGE0 + i );

		GX_SetTexCoordGen( GX_TEXCOORD0 + i, GX_TG_MTX2x4, GX_TG_TEX0 + i, GX_IDENTITY );
		GX_SetTevDirect( st );
		GX_SetTevOrder( st, GX_TEXCOORD0 + i, GX_TEXMAP0, GX_COLORNULL );
		GX_SetTevKColorSel( st, wsel[i] );
		GX_SetTevKAlphaSel( st, GX_TEV_KASEL_K0_A );
		if( i == 0 )
			GX_SetTevColorIn( st, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC );
		else
			GX_SetTevColorIn( st, GX_CC_CPREV, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO );
		GX_SetTevColorOp( st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		GX_SetTevAlphaIn( st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST );
		GX_SetTevAlphaOp( st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	}
	if( r_dof_debug.value == 1.0f )
	{
		/* each layer's tint at half strength: shows where the circles step */
		const u8 st = (u8)( GX_TEVSTAGE0 + DOF_TAPS );

		GX_SetTevDirect( st );
		GX_SetTevOrder( st, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		GX_SetTevKColorSel( st, GX_TEV_KCSEL_1_2 );
		GX_SetTevKAlphaSel( st, GX_TEV_KASEL_K0_A );
		GX_SetTevColorIn( st, GX_CC_CPREV, GX_CC_C1, GX_CC_KONST, GX_CC_ZERO );
		GX_SetTevColorOp( st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		GX_SetTevAlphaIn( st, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST );
		GX_SetTevAlphaOp( st, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	}
	GX_ClearVtxDesc();
	GX_SetVtxDesc( GX_VA_POS, GX_DIRECT );
	GX_SetVtxAttrFmt( GX_VTXFMT7, GX_VA_POS, GX_POS_XYZ, GX_F32, 0 );
	for( i = 0; i < DOF_TAPS; i++ )
	{
		GX_SetVtxDesc( GX_VA_TEX0 + i, GX_DIRECT );
		GX_SetVtxAttrFmt( GX_VTXFMT7, GX_VA_TEX0 + i, GX_TEX_ST, GX_F32, 0 );
	}
	GX_InvVtxCache();

	y0 = (f32)DOF_EDGE;
	y1 = (f32)( DOF_EDGE + rows );
	/* 3) behind the focus, nearest (smallest circle) first */
	for( i = 0; i < DOF_MAX_FAR; i++ )
	{
		const float c = blur * far_frac[i];
		const GXColor dbg = { 0, (u8)( 60 + i * 45 ), 255, 255 };

		if( c < 0.75f )
			continue;
		R_GXDofLayer( R_GXDofDepth( focus / ( 1.0f - far_frac[i] ), zfar ), true, c * 0.25f, bw, bh,
			0.0f, y0, (f32)efb_w, y1, 220, r_dof_debug.value == 1.0f ? dbg : nodbg );
		layers++;
	}
	/* in front of it, the circle growing as the subject nears the lens */
	for( i = 0; i < DOF_MAX_NEAR; i++ )
	{
		const float c = blur * near_frac[i], d = focus / ( 1.0f + near_frac[i] );
		const GXColor dbg = { 255, (u8)( 60 + i * 50 ), 0, 255 };

		if( c < 0.75f || d <= DOF_ZNEAR + 1.0f )
			continue;
		R_GXDofLayer( R_GXDofDepth( d, zfar ), false, c * 0.25f, bw, bh,
			0.0f, y0, (f32)efb_w, y1, 220, r_dof_debug.value == 1.0f ? dbg : nodbg );
		layers++;
	}

	/* leave defaults for whoever draws next */
	GX_SetZMode( GX_FALSE, GX_ALWAYS, GX_FALSE );
	GX_SetBlendMode( GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP );
	for( i = 0; i < DOF_TAPS + 1; i++ )
	{
		GX_SetTevKColorSel( (u8)( GX_TEVSTAGE0 + i ), GX_TEV_KCSEL_1 );
		GX_SetTevKAlphaSel( (u8)( GX_TEVSTAGE0 + i ), GX_TEV_KASEL_1 );
	}
	GX_SetNumTevStages( 1 );
	GX_SetNumTexGens( 1 );
	GX_SetNumChans( 1 );
	GX_SetTexCoordGen( GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY );
	GX_SetTevOrder( GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0 );
	GX_SetTevOp( GX_TEVSTAGE0, GX_PASSCLR );
	GX_ClearVtxDesc();
	GX_InvalidateTexAll();

	if( dof_frames++ == 0 || ( r_dof_debug.value == 2.0f && ( dof_frames % 30 ) == 0 ))
		gEngfuncs.Con_Reportf( "Xash3D GameCube: dof focus=%.0f%s blur=%.1f layers=%d copy=%ux%u zfar=%.0f\n",
			focus, dof_focus_cv->value <= 0.0f ? " (auto)" : "", blur, layers, bw, bh, zfar );
	return true;
}

/* ---- distance haze ---- */

static struct
{
	char	spec[64];
	qboolean on;
	float	start, end;
	GXColor	col;
} haze;

qboolean R_GXHazeActive( void )
{
	static cvar_t *cine_haze_cv;
	static int haze_logs;
	static float haze_logged;
	const char *src = r_haze.string;

	/* a film shot's haze= keys (cl_cine.c) win over r_haze while it plays */
	if( !cine_haze_cv )
		cine_haze_cv = gEngfuncs.pfnGetCvarPointer( "cine_haze" );
	if( cine_haze_cv && cine_haze_cv->string && cine_haze_cv->string[0] )
		src = cine_haze_cv->string;
	if( Q_strncmp( src, haze.spec, sizeof( haze.spec ) - 1 ))
	{
		const qboolean was = haze.on;
		float v[5] = { 0, 0, 150, 156, 160 };
		char *p;
		int n;

		Q_strncpy( haze.spec, src, sizeof( haze.spec ));
		p = haze.spec;
		for( n = 0; n < 5; n++ )
		{
			char *end;
			const float f = (float)strtod( p, &end );

			if( end == p )
				break;
			v[n] = f;
			p = end;
		}
		haze.on = n >= 2 && v[1] > v[0] && v[0] >= 0.0f;
		haze.start = v[0];
		haze.end = v[1];
		haze.col.r = (u8)bound( 0.0f, v[2], 255.0f );
		haze.col.g = (u8)bound( 0.0f, v[3], 255.0f );
		haze.col.b = (u8)bound( 0.0f, v[4], 255.0f );
		haze.col.a = 255;
		/* a rolling haze changes every frame: log the switches, the first few, and each
		 * time the start has moved a tenth since the last line */
		if( haze.on != was || haze_logs < 4 || fabsf( haze.start - haze_logged ) >= 0.1f * Q_max( haze_logged, 100.0f ))
		{
			haze_logs++;
			haze_logged = haze.start;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: haze %s start=%.0f end=%.0f colour=%u,%u,%u\n",
				haze.on ? "on" : "off", haze.start, haze.end, haze.col.r, haze.col.g, haze.col.b );
		}
	}
	/* a MOHAA far plane is the map's own fog and wins */
	return haze.on && R_GXMapFarplane() <= 0.0f;
}

/* Arms the haze for the world projection's planes; false when off. */
qboolean R_GXHazeSet( f32 z_near, f32 z_far )
{
	if( !R_GXHazeActive())
		return false;
	GX_SetFog( GX_FOG_PERSP_LIN, haze.start, haze.end, z_near, z_far, haze.col );
	return true;
}

#endif /* XASH_GAMECUBE */
