/* Native GX playback of the ATI Pipe Dream stage, instruments and movie edit.
 * Positions and normals are prepacked into indexed GX display lists. SOA
 * bone keys, sampled bounds, lights and the camera follow the audio clock.
 */
#include <gccore.h>
#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "balls_bin.h"
#include "bones_bin.h"
#include "flypath_bin.h"
#include "glow_bin.h"
#include "intro_audio.h"

extern const u8 marimba_mesh_bin[], marimba_mesh_end[];

/* room_blob.S keeps these 32-byte aligned so GX can read them in place. */
extern const u8 room_bin[];
extern const u8 room_bin_end[];
extern const u8 lights_bin[];
extern const u8 lights_bin_end[];
extern const u8 surface_bin[];
extern const u8 surface_bin_end[];
extern const u8 shadow_bin[];
extern const u8 shadow_bin_end[];

#define AMSC_MAGIC 0x414D5343u
#define AMSC_VERSION 3u
#define AMSC_MAX_GROUPS 640u

/* Same names the GameCube host uses. fps_max 60 and gl_vsync 0 are the G284
 * lock: the retrace is the clock, and the host does not also sleep.
 * r_lighting_extended 1 keeps the room on the hardware lights.
 * gl_overbright stays 0 here. The engine turns it on for half-bright
 * lightmaps. These walls are full-range CMPR color maps, and ×2 clips them. */
static const f32 cv_fps_max = 60.0f;
static const f32 cv_gl_vsync = 0.0f;
static const f32 cv_gl_overbright = 0.0f;
static const f32 cv_r_lighting_extended = 1.0f;

static void *xfbs[2];
static int which_fb;
static int flip_pending;
static u32 flip_retrace;
static volatile u32 gc_retraces;
static GXRModeObj *rmode;

static void gc_post_retrace(u32 retrace_cnt)
{
	(void)retrace_cnt;
	gc_retraces++;
}

static u32 rd_u32(const u8 **p, const u8 *end)
{
	const u8 *s = *p;
	u32 v;

	if ((size_t)(end - s) < 4)
		return 0;
	v = ((u32)s[0] << 24) | ((u32)s[1] << 16) | ((u32)s[2] << 8) | s[3];
	*p = s + 4;
	return v;
}

static f32 rd_f32(const u8 **p, const u8 *end)
{
	union {
		u32 u;
		f32 f;
	} bits;

	bits.u = rd_u32(p, end);
	return bits.f;
}

static u16 rd_u16(const u8 **p, const u8 *end)
{
	const u8 *s = *p;

	if ((size_t)(end - s) < 2)
		return 0;
	*p = s + 2;
	return (u16)((s[0] << 8) | s[1]);
}

static void init_video(void)
{
	void *fb;

	VIDEO_Init();
	rmode = VIDEO_GetPreferredMode(NULL);
#ifdef FORCE_PAL
	/* Test build: 50 Hz PAL output even where the console or emulator reports NTSC. */
	rmode = &TVPal528IntDf;
#endif
	/* A 640-wide picture sent through a 640-wide VI window is squeezed to about
	 * 91% on a 4:3 screen (the VI scans 720 pixels). Scale it across the full
	 * 720 so the picture fills the screen like the 4:3 ATI movie. */
	static GXRModeObj full_width;
	full_width = *rmode;
	full_width.viWidth = 720;
	full_width.viXOrigin = 0;
	rmode = &full_width;
	fb = SYS_AllocateFramebuffer(rmode);
	xfbs[0] = MEM_K0_TO_K1(fb);
	fb = SYS_AllocateFramebuffer(rmode);
	xfbs[1] = fb ? MEM_K0_TO_K1(fb) : NULL;
	/* The first picture is already in buffer 0. Draw the next one into the
	 * other buffer so the scanout is not overwritten mid-field. */
	which_fb = xfbs[1] ? 1 : 0;
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfbs[0]);
	VIDEO_SetBlack(FALSE);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();
	VIDEO_SetPostRetraceCallback(gc_post_retrace);
	SYS_Report("mesh-frame: xfb %u  fps_max %.0f gl_vsync %.0f overbright %.0f lighting %.0f\n",
		xfbs[1] ? 2u : 1u, cv_fps_max, cv_gl_vsync, cv_gl_overbright, cv_r_lighting_extended);
}

static void init_gx(void)
{
	const u32 fifo_bytes = 96 * 1024;
	void *fifo = memalign(32, fifo_bytes);
	f32 yscale;
	u32 xfb_h;

	memset(fifo, 0, fifo_bytes);
	GX_Init(fifo, fifo_bytes);
	GX_SetCopyClear((GXColor){46, 16, 42, 255}, 0x00FFFFFF);
	GX_SetViewport(0.0f, 0.0f, rmode->fbWidth, rmode->efbHeight, 0.0f, 1.0f);
	yscale = GX_GetYScaleFactor(rmode->efbHeight, rmode->xfbHeight);
	xfb_h = GX_SetDispCopyYScale(yscale);
	GX_SetScissor(0, 0, rmode->fbWidth, rmode->efbHeight);
	GX_SetDispCopySrc(0, 0, rmode->fbWidth, rmode->efbHeight);
	GX_SetDispCopyDst(rmode->fbWidth, xfb_h);
	GX_SetCopyFilter(rmode->aa, rmode->sample_pattern, GX_TRUE, rmode->vfilter);
	/* One full image per vsync. Field copies left the other field at the clear color. */
	GX_SetFieldMode(GX_FALSE, GX_DISABLE);
#ifdef NO_DITHER
	GX_SetDither(GX_FALSE);
#endif
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
	GX_SetColorUpdate(GX_TRUE);
	GX_SetAlphaUpdate(GX_FALSE);
	GX_CopyDisp(xfbs[0], GX_TRUE);
	GX_SetDispCopyGamma(GX_GM_1_0);
}

/* Lights taken from Scenes/Animusic.ati (453-byte shape records, position at +156).
 * pointLightShape3 sits over the marimba. AMBI_FillBackLeft_BLUE is the cool fill. */
static u8 scale_u8(u8 c, f32 fade)
{
	int v = (int)((f32)c * fade + 0.5f);

	if (v < 0)
		v = 0;
	if (v > 255)
		v = 255;
	return (u8)v;
}

static GXColor scale_rgb(u8 r, u8 g, u8 b, f32 fade)
{
	GXColor c;

	c.r = scale_u8(r, fade);
	c.g = scale_u8(g, fade);
	c.b = scale_u8(b, fade);
	c.a = 255;
	return c;
}

/* FastRT color keys from Scenes/Animusic.ati, then the two static washes.
 * Indices 0..6 pulse. 7 is the purple light over the marimba, 8 the blue fill. */
#define LITE_MAX 12
static struct {
	f32 x, y, z, dx, dy, dz, cone, range;
	u8 animated, r, g, b;
	const u8 *keys;
} lites[LITE_MAX];
static u32 lite_n, lite_keys;
static f32 lite_step;

static void light_rgb(u32 i, f32 song, u8 *r, u8 *g, u8 *b)
{
	f32 f, u;
	u32 i0, i1;
	const u8 *a, *c;

	if (i >= lite_n || !lites[i].animated || lite_keys < 2 || lite_step <= 0.0f) {
		*r = i < lite_n ? lites[i].r : 255;
		*g = i < lite_n ? lites[i].g : 228;
		*b = i < lite_n ? lites[i].b : 196;
		return;
	}
	f = (song + 10.0f) / lite_step;
	f = f - (f32)lite_keys * floorf(f / (f32)lite_keys);
	if (f < 0.0f)
		f = 0.0f;
	i0 = (u32)f;
	if (i0 >= lite_keys)
		i0 = lite_keys - 1;
	i1 = i0 + 1;
	if (i1 >= lite_keys)
		i1 = 0;
	u = f - (f32)i0;
	a = lites[i].keys + i0 * 3;
	c = lites[i].keys + i1 * 3;
	*r = (u8)((f32)a[0] + ((f32)c[0] - (f32)a[0]) * u);
	*g = (u8)((f32)a[1] + ((f32)c[1] - (f32)a[1]) * u);
	*b = (u8)((f32)a[2] + ((f32)c[2] - (f32)a[2]) * u);
}

/* Test build: scale the purple ambient wash (percent) to compare lighting with the ATI movie. */
/* Test option: scales only the green of the ambient wash (ATI wall is less saturated). */
#ifndef AMB_G_PCT
#define AMB_G_PCT 100
#endif
#ifndef AMB_PCT
#define AMB_PCT 100
#endif
/* Test build: scale the white top light (percent). */
#ifndef WHITE_PCT
#define WHITE_PCT 100
#endif
/* Test build: scale the salmon key light (percent). */
#ifndef KEY_PCT
#define KEY_PCT 100
#endif
#ifndef DA_KIND
#define DA_KIND GX_DA_MEDIUM
#endif
/* Test build: scale the blue room fill light (percent). */
#ifndef ROOM_PCT
#define ROOM_PCT 100
#endif
#define KEYC(v) ((v) * KEY_PCT / 100 > 255 ? 255 : (v) * KEY_PCT / 100)
static void put_point(GXLightObj *obj, u32 index, f32 song, const Mtx view,
	f32 fx, f32 fy, f32 fz, u8 cr, u8 cg, u8 cb, f32 fade, u32 lightid)
{
	guVector p;
	u8 r, g, b;

	if (index < lite_n) {
		p.x = lites[index].x;
		p.y = lites[index].y;
		p.z = lites[index].z;
		light_rgb(index, song, &r, &g, &b);
	} else {
		p.x = fx;
		p.y = fy;
		p.z = fz;
		r = cr;
		g = cg;
		b = cb;
	}
	guVecMultiply(view, &p, &p);
	GX_InitLightPos(obj, p.x, p.y, p.z);
	GX_InitLightColor(obj, scale_rgb(r, g, b, fade));
	GX_InitLightAttn(obj, 1, 0, 0, 1, 0, 0);
	if (index < lite_n && lites[index].cone > 0 && lites[index].cone < 90) {
		guVector dir = {lites[index].dx, lites[index].dy, lites[index].dz};
		guVector camera_dir;
		guVecMultiplySR(view, &dir, &camera_dir);
		GX_InitLightDir(obj, camera_dir.x, camera_dir.y, camera_dir.z);
		GX_InitLightSpot(obj, lites[index].cone, GX_SP_COS);
	}
	if (index < lite_n && lites[index].range > 1)
		GX_InitLightDistAttn(obj, lites[index].range, 0.75f, DA_KIND);
	GX_LoadLightObj(obj, (u8)lightid);
}

static GXLightObj instrument_spec ATTRIBUTE_ALIGN(32);

static void setup_warm_tev(const Mtx view, f32 song, f32 fade)
{
	static GXLightObj key ATTRIBUTE_ALIGN(32);
	static GXLightObj fill ATTRIBUTE_ALIGN(32);
	static GXLightObj gold ATTRIBUTE_ALIGN(32), white ATTRIBUTE_ALIGN(32), rim ATTRIBUTE_ALIGN(32);
	static GXLightObj warm ATTRIBUTE_ALIGN(32);
	static GXLightObj green ATTRIBUTE_ALIGN(32);
	static int chans_ready;
	guVector spec_dir = {1.1f, 140.0f, 231.7f};
	f32 len = sqrtf(spec_dir.x * spec_dir.x + spec_dir.y * spec_dir.y + spec_dir.z * spec_dir.z);
	Mtx rot;

	/* The opening pipes are warm. Light 0 stays salmon for the whole song,
	 * light 5 is the orange spot over the north end until two minutes in,
	 * and the red spot sits on the west banks. Light 3 is the green that
	 * arrives with the marimba. The purple wash stays in the ambient. */
	put_point(&key, 0, song, view, -3.8f, 193.3f, 9.7f, KEYC(255), KEYC(115), KEYC(97), fade, GX_LIGHT0);
	/* Reserve the seventh diffuse slot for the animated salmon spotlight. */
	put_point(&fill, 6, song, view, -54.8f, 178.2f, 40.4f, 255, 115, 96, fade, GX_LIGHT2);
	put_point(&warm, 5, song, view, -183.4f, 159.2f, 286.5f, 255, 135, 77, fade, GX_LIGHT4);
	put_point(&green, 3, song, view, 3.6f, 204.3f, 205.1f, 199, 255, 122, fade, GX_LIGHT5);

	put_point(&gold, 1, song, view, -133, 279, 59, 255, 219, 77, fade, GX_LIGHT3);
	put_point(&white, 4, song, view, -104, 420, 267, 255 * WHITE_PCT / 100 > 255 ? 255 : 255 * WHITE_PCT / 100, 250 * WHITE_PCT / 100 > 255 ? 255 : 250 * WHITE_PCT / 100, 232 * WHITE_PCT / 100 > 255 ? 255 : 232 * WHITE_PCT / 100, fade, GX_LIGHT6);
	put_point(&rim, 2, song, view, 53, 96, 298, 255, 240, 155, fade, GX_LIGHT7);

	guMtxCopy(view, rot);
	rot[0][3] = rot[1][3] = rot[2][3] = 0.0f;
	spec_dir.x /= len;
	spec_dir.y /= len;
	spec_dir.z /= len;
	guVecMultiply(rot, &spec_dir, &spec_dir);
	GX_InitSpecularDir(&instrument_spec, spec_dir.x, spec_dir.y, spec_dir.z);
	GX_InitLightShininess(&instrument_spec, 12.0f);
	GX_InitLightColor(&instrument_spec, scale_rgb(255, 236, 220, fade));
	GX_LoadLightObj(&instrument_spec, GX_LIGHT1);
	GX_SetChanAmbColor(GX_COLOR0A0, scale_rgb(57 * AMB_PCT / 100, 53 * AMB_PCT / 100 * AMB_G_PCT / 100, 92 * AMB_PCT / 100, fade));

	if (chans_ready)
		return;
	chans_ready = 1;
	GX_SetNumChans(2);
	GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT0 | GX_LIGHT2 | GX_LIGHT3 | GX_LIGHT4 | GX_LIGHT5 | GX_LIGHT6 | GX_LIGHT7, GX_DF_CLAMP, GX_AF_SPOT);
	GX_SetChanAmbColor(GX_COLOR0A0, scale_rgb(57 * AMB_PCT / 100, 53 * AMB_PCT / 100 * AMB_G_PCT / 100, 92 * AMB_PCT / 100, fade));
	GX_SetChanMatColor(GX_COLOR0A0, (GXColor){230, 170, 80, 255});
	GX_SetChanCtrl(GX_COLOR1A1, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT1, GX_DF_NONE, GX_AF_SPEC);
	GX_SetChanAmbColor(GX_COLOR1A1, (GXColor){0, 0, 0, 255});
	GX_SetChanMatColor(GX_COLOR1A1, (GXColor){255, 244, 230, 255});

	GX_SetNumTexGens(0);
	GX_SetNumIndStages(0);
	GX_SetNumTevStages(2);
	GX_SetTevKColor(GX_KCOLOR0, (GXColor){232, 206, 186, 255});

	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K0);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_KONST, GX_CC_RASC, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_1);

	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR1A1);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ONE, GX_CC_RASC, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE1, GX_TEV_KASEL_1);
}

#define POS_FRAC 6
#define NRM_FRAC 14

static s16 q_pos(f32 v)
{
	int q = (int)roundf(v * (f32)(1 << POS_FRAC));

	if (q > 32767)
		q = 32767;
	if (q < -32768)
		q = -32768;
	return (s16)q;
}

static s16 q_nrm(f32 v)
{
	int q = (int)roundf(v * (f32)(1 << NRM_FRAC));

	if (q > 32767)
		q = 32767;
	if (q < -32768)
		q = -32768;
	return (s16)q;
}

/* 0 bars, 1 brass arms, 2 rubber, 3 drum and pipe metal, 4 strings,
 * 5 tubular bells, 6 cymbals. */
extern const u8 chrome_bin[];
static GXTexObj chrome_tex, cymbal_shading_tex, cymbal_env_tex;

static void reflection_matrix(Mtx basis)
{
	Mtx uv;
	for (unsigned i = 0; i < 3; ++i) {
		uv[0][i] = basis[0][i] * 0.5f;
		uv[1][i] = basis[1][i] * -0.5f;
	}
	uv[0][3] = uv[1][3] = 0.5f;
	GX_LoadTexMtxImm(uv, GX_TEXMTX1, GX_MTX2x4);
}

/* GX interpolates a vertex highlight across an entire bell facet. Sample
 * the cylindrical highlight per pixel, with a softer return below the lamp. */
static u8 bell_lobe[64*4] ATTRIBUTE_ALIGN(32), bell_height[8*32] ATTRIBUTE_ALIGN(32);
static GXTexObj bell_lobe_tex, bell_height_tex, bar_spec_tex;
static u8 bar_spec[64*64] ATTRIBUTE_ALIGN(32);

static void init_bar_specular(void)
{
	for (unsigned y=0; y<64; ++y) {
		f32 ny = 1-(y+.5f)/32;
		for (unsigned x=0; x<64; ++x) {
			f32 nx = (x+.5f)/32-1;
			f32 nz = sqrtf(fmaxf(0,1-nx*nx-ny*ny));
			f32 half_dot = fmaxf(0,.12f*nx+.83f*ny+.545f*nz);
			bar_spec[(y/4*8+x/8)*32+(y%4)*8+x%8] = scale_u8(255,powf(half_dot,16));
		}
	}
	DCFlushRange(bar_spec,sizeof(bar_spec));
	GX_InitTexObj(&bar_spec_tex,bar_spec,64,64,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
}


static f32 clampf(f32 v, f32 lo, f32 hi);

static void init_bell_highlight(void)
{
	for (unsigned x=0; x<64; ++x) {
		f32 normal_x = (x+.5f)/32-1;
		f32 distance = (normal_x-.46f)/.40f;
		for (unsigned y=0; y<4; ++y)
			bell_lobe[(x/8)*32+y*8+x%8] = scale_u8(255,expf(-distance*distance));
	}
	for (unsigned y=0; y<32; ++y) {
		f32 h = clampf(((y+.5f)/32-.12f)/.58f,0,1);
		memset(bell_height+y*8,scale_u8(255,h*h*(3-2*h)),8);
	}
	DCFlushRange(bell_lobe,sizeof(bell_lobe));
	DCFlushRange(bell_height,sizeof(bell_height));
	GX_InitTexObj(&bell_lobe_tex,bell_lobe,64,4,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObj(&bell_height_tex,bell_height,8,32,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
}

static void apply_bell_highlight(f32 fade)
{
	Mtx height = {{0,0,0,.5f},{0,1.f/54.f,0,-209.f/54.f},{0,0,0,1}};
	GX_LoadTexMtxImm(height,GX_TEXMTX4,GX_MTX2x4);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1,GX_TG_MTX2x4,GX_TG_POS,GX_TEXMTX4);
	GX_LoadTexObj(&bell_lobe_tex,GX_TEXMAP5);
	GX_LoadTexObj(&bell_height_tex,GX_TEXMAP6);
	GX_SetNumTevStages(6);
	GX_SetTevKColor(GX_KCOLOR3,scale_rgb(176,180,92,fade));
	GX_SetTevOrder(GX_TEVSTAGE4,GX_TEXCOORD0,GX_TEXMAP5,GX_COLORNULL);
	GX_SetTevKColorSel(GX_TEVSTAGE4,GX_TEV_KCSEL_K3);
	GX_SetTevColorIn(GX_TEVSTAGE4,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE4,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVREG0);
	GX_SetTevOrder(GX_TEVSTAGE5,GX_TEXCOORD1,GX_TEXMAP6,GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE5,GX_CC_ZERO,GX_CC_C0,GX_CC_TEXC,GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE5,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	for (u8 stage=GX_TEVSTAGE4;stage<=GX_TEVSTAGE5;++stage) {
		GX_SetTevAlphaIn(stage,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
		GX_SetTevAlphaOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	}
}

/* oColorSpec stores the exponent and tints on the DrumCycle mesh. GX
 * interpolates N.H across the posed mesh and samples the power per pixel. */
static u8 drum_power[128*4] ATTRIBUTE_ALIGN(32);
static GXTexObj drum_power_tex;
static void init_drum_power(void)
{
	for (unsigned x=0;x<128;++x)
		for (unsigned y=0;y<4;++y)
			drum_power[(x/8)*32+y*8+x%8]=scale_u8(255,powf(x/127.f,8.464f));
	DCFlushRange(drum_power,sizeof(drum_power));
	GX_InitTexObj(&drum_power_tex,drum_power,128,4,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObjFilterMode(&drum_power_tex,GX_LINEAR,GX_LINEAR);
}

static void drum_brass_highlights(Mtx local, const guVector *eye, f32 song, f32 fade)
{
	guVector rest={-73.28f,57.18f,30.53f},center,to_eye;
	guVecMultiply(local,&rest,&center);
	guVecSub(eye,&center,&to_eye);
	guVecNormalize(&to_eye);
	f32 energy[2]={0,0};
	guVector half[2];
	GXColor tint[2];
	for (unsigned i=0;i<7 && i<lite_n;++i) {
		guVector light={lites[i].x-center.x,lites[i].y-center.y,lites[i].z-center.z};
		guVecNormalize(&light);
		f32 cosine=-(light.x*lites[i].dx+light.y*lites[i].dy+light.z*lites[i].dz);
		f32 cutoff=cosf(lites[i].cone*M_PI/180.f);
		f32 gain=clampf((cosine-cutoff)/fmaxf(.001f,1-cutoff),0,1);
		u8 r,g,b;
		light_rgb(i,song,&r,&g,&b);
		f32 score=gain*(r+g+b);
		unsigned slot=energy[0]<energy[1]?0:1;
		if (score<=energy[slot]) continue;
		energy[slot]=score;
		guVecAdd(&light,&to_eye,&half[slot]);
		guVecNormalize(&half[slot]);
		tint[slot]=scale_rgb(r,.9635f*g,.801f*b,.70f*gain*fade);
	}
	GX_LoadTexObj(&drum_power_tex,GX_TEXMAP5);
	unsigned count=0;
	for (unsigned j=0;j<2;++j) {
		if (!energy[j]) continue;
		Mtx uv={{0,0,0,.5f/128},{0,0,0,.5f},{0,0,0,1}};
		for (unsigned k=0;k<3;++k)
			uv[0][k]=(half[j].x*local[0][k]+half[j].y*local[1][k]+half[j].z*local[2][k])*127.f/128;
		u8 coord=GX_TEXCOORD0+count, matrix=GX_TEXMTX4+3*count,stage=GX_TEVSTAGE1+count;
		GX_LoadTexMtxImm(uv,matrix,GX_MTX2x4);
		GX_SetTexCoordGen(coord,GX_TG_MTX2x4,GX_TG_NRM,matrix);
		GX_SetTevKColor(GX_KCOLOR2+count,tint[j]);
		GX_SetTevKColorSel(stage,GX_TEV_KCSEL_K2+count);
		GX_SetTevOrder(stage,coord,GX_TEXMAP5,GX_COLORNULL);
		GX_SetTevColorIn(stage,GX_CC_ZERO,GX_CC_KONST,GX_CC_TEXC,GX_CC_CPREV);
		GX_SetTevColorOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
		GX_SetTevAlphaIn(stage,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
		GX_SetTevAlphaOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
		++count;
	}
	GX_SetNumTexGens(count);
	u8 end=GX_TEVSTAGE1+count;
	GX_SetTevOrder(end,GX_TEXCOORDNULL,GX_TEXMAP_NULL,GX_COLORNULL);
	/* ATI's projection uses the full cone angle. Fade the warm direct
	 * response into the room's indirect wash as the rotor leaves the beam. */
	f32 visibility=1;
	if (lite_n>3) {
		guVector ray={center.x-lites[3].x,center.y-lites[3].y,center.z-lites[3].z};
		guVecNormalize(&ray);
		f32 cosine=ray.x*lites[3].dx+ray.y*lites[3].dy+ray.z*lites[3].dz;
		f32 edge=cosf(lites[3].cone*M_PI/360.f);
		f32 inner=cosf(.55f*lites[3].cone*M_PI/360.f);
		visibility=clampf((cosine-edge)/(inner-edge),0,1);
	}
	u8 direct=scale_u8(255,visibility);
	GX_SetTevKColor(GX_KCOLOR1,(GXColor){direct,direct,direct,255});
	GX_SetTevKColorSel(end,GX_TEV_KCSEL_K1);
	GX_SetTevColor(GX_TEVREG2,scale_rgb(30,10,24,fade));
	GX_SetTevColorIn(end,GX_CC_C2,GX_CC_CPREV,GX_CC_KONST,GX_CC_ZERO);
	GX_SetTevColorOp(end,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_2,GX_TRUE,GX_TEVPREV);
	GX_SetTevAlphaIn(end,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
	GX_SetTevAlphaOp(end,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GX_SetNumTevStages(2+count);
}

static void apply_material(u32 mat, f32 fade)
{
	u8 kr, kg, kb, br, bg, bb;

	if (mat == 1) {
		kr = 196; kg = 164; kb = 112;
		br = 214; bg = 186; bb = 130;
	} else if (mat == 7) {
		/* The marimba linkages use diffuse light without an environment return. */
		kr = 164; kg = 148; kb = 118;
		br = 193; bg = 181; bb = 162;
	} else if (mat == 2) {
		kr = 48; kg = 42; kb = 40;
		br = 70; bg = 62; bb = 58;
	} else if (mat == 8) {
		/* DrumCycle oColorSpec uses brass diffuse and a separate white highlight. */
		/* Match the film exposure after the doubled linear lighting sum. */
		kr = 137; kg = 102; kb = 51;
		br = 255; bg = 255; bb = 255;
	} else if (mat == 9) {
		/* Tom and bass hoops use the darker oColorSpecEnvMap metal. */
		kr = 98; kg = 102; kb = 98;
		br = 184; bg = 185; bb = 178;
	} else if (mat == 3) {
		kr = 168; kg = 164; kb = 176;
		br = 198; bg = 194; bb = 206;
	} else if (mat == 4) {
		/* oStrings_am.ssh vColor (1, 1, 0.6). */
#ifdef STRING_GOLD
		kr = 255; kg = 190; kb = 40;
		br = 255; bg = 200; bb = 50;
#elif defined(STRING_GRAY)
		kr = 150; kg = 145; kb = 130;
		br = 170; bg = 165; bb = 150;
#else
		kr = 230; kg = 220; kb = 120;
		br = 255; bg = 244; bb = 150;
#endif
	} else if (mat == 5) {
		kr = 74; kg = 68; kb = 8;
		br = 236; bg = 204; bb = 72;
	} else if (mat == 6) {
		kr = 214; kg = 176; kb = 64;
		br = 240; bg = 210; bb = 96;
	} else {
		/* The unlit brass faces stay dark between the raised specular bands. */
		kr = 101; kg = 87; kb = 54;
		br = 230; bg = 224; bb = 122;
	}
	GX_SetTevKColor(GX_KCOLOR0, scale_rgb(kr, kg, kb, fade));
	GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(br, bg, bb, fade));
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_NRM, GX_TEXMTX1);
	GX_SetNumTevStages(mat == 2 || mat == 7 ? 1 : mat == 8 ? 2 : 4);
	GX_SetTevOrder(GX_TEVSTAGE2, GX_TEXCOORD0, GX_TEXMAP1, GX_COLORNULL);
	/* Keep the diffuse base and add back the bright, tinted environment return. */
	GXColor env = mat == 5 ? scale_rgb(20,20,5,fade) : scale_rgb(16,14,10,fade);
	GX_SetTevKColor(GX_KCOLOR2, env);
	GX_SetTevKColorSel(GX_TEVSTAGE2, GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_KONST, GX_CC_TEXC, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	GX_SetTevAlphaIn(GX_TEVSTAGE2, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
	GX_SetTevAlphaOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	if (mat != 2) {
		GX_SetTevOrder(GX_TEVSTAGE3, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
		GX_SetTevColorIn(GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_ONE, GX_CC_C0, GX_CC_CPREV);
		GX_SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
		GX_SetTevAlphaIn(GX_TEVSTAGE3, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	if (mat == 5) apply_bell_highlight(fade);
	if (mat == 0) {
		GX_LoadTexObj(&bar_spec_tex,GX_TEXMAP5);
		GX_SetNumTevStages(5);
		GX_SetTevKColor(GX_KCOLOR3,scale_rgb(74,68,46,fade));
		GX_SetTevKColorSel(GX_TEVSTAGE4,GX_TEV_KCSEL_K3);
		GX_SetTevOrder(GX_TEVSTAGE4,GX_TEXCOORD0,GX_TEXMAP5,GX_COLORNULL);
		GX_SetTevColorIn(GX_TEVSTAGE4,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_CPREV);
		GX_SetTevColorOp(GX_TEVSTAGE4,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
		GX_SetTevAlphaIn(GX_TEVSTAGE4,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
		GX_SetTevAlphaOp(GX_TEVSTAGE4,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	}
}

/* Animusic.pth, big-endian: magic, count, dt, song-to-path offset, then
 * count * (x,y,z, qx,qy,qz,qw). Song 0 is path time 10 (Sushi2.ini startTime).
 * The movie stays in the aisle until its first cut; the path takes over there
 * so the later cuts land on the same frames as the film. */
#define PATH_MAGIC 0x43414d32u
#define BALL_MAGIC 0x42414C34u
static const u8 *fly, *fly_cuts;
static u32 fly_n;
static f32 fly_dt, fly_origin;

extern const u8 ball_env_bin[], ball_env_end[];
static const u8 *ball_env_slots;
static GXTexObj ball_env[8][3];
struct visible_ball { guVector eye, motion; u32 id; };
static struct visible_ball *visible_balls;
static s16 *ball_pos, *ball_nrm;
static void *ball_dl;
static u32 ball_dl_bytes, ball_n, ball_ns;
static f32 ball_c[3], ball_dt, ball_scale;
static const u8 *ball_xyz, *ball_blocks, *ball_visibility;
static u32 visibility_stride;
static u32 blocks_per_ball;

static s16 rd_s16_be(const u8 *s)
{
	return (s16)(((u16)s[0] << 8) | s[1]);
}

static f32 clampf(f32 v, f32 lo, f32 hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static void fly_sample(f32 song, f32 out[7])
{
	f32 f = clampf(song / fly_dt, 0, fly_n - 1);
	u32 i = (u32)f, k;
	u32 next = i + (i + 1 < fly_n && !fly_cuts[i + 1]);
	f32 u = f - i, dot, len, bv;
	f32 a[7], b[7];
	const u8 *pa = fly + i*28, *pb = fly + next*28;
	for (k = 0; k < 7; ++k) {
		a[k] = rd_f32(&pa, fly_cuts);
		b[k] = rd_f32(&pb, fly_cuts);
	}
	dot = a[3] * b[3] + a[4] * b[4] + a[5] * b[5] + a[6] * b[6];
	for (k = 0; k < 3; k++)
		out[k] = a[k] + (b[k] - a[k]) * u;
	for (k = 3; k < 7; k++) {
		bv = dot < 0.0f ? -b[k] : b[k];
		out[k] = a[k] + (bv - a[k]) * u;
	}
	len = sqrtf(out[3] * out[3] + out[4] * out[4] + out[5] * out[5] + out[6] * out[6]);
	if (len > 1e-6f) {
		out[3] /= len;
		out[4] /= len;
		out[5] /= len;
		out[6] /= len;
	}
}

/* Rotate the view basis from the sampled ATI camera orientation. */
static int camera_now(f32 song, guVector *eye, guVector *at, guVector *upv)
{
	f32 s[7];
	f32 qx, qy, qz, qw, fx, fy, fz, ux, uy, uz, len;

	if (!fly) {
		*eye = (guVector){-199.0f, 86.6f, 207.2f};
		*at = (guVector){-200.0f, 67.6f, 109.2f};
		*upv = (guVector){0.0f, 1.0f, 0.0f};
		return 0;
	}
	fly_sample(song, s);
	qx = s[3];
	qy = s[4];
	qz = s[5];
	qw = s[6];
	/* View rotation: row 2 is camera +Z, so the look direction is -row 2. */
	fx = -(2.0f * (qx * qz - qw * qy));
	fy = -(2.0f * (qy * qz + qw * qx));
	fz = -(1.0f - 2.0f * (qx * qx + qy * qy));
	ux = 2.0f * (qx * qy + qw * qz);
	uy = 1.0f - 2.0f * (qx * qx + qz * qz);
	uz = 2.0f * (qy * qz - qw * qx);
	len = sqrtf(fx * fx + fy * fy + fz * fz);
	if (len > 1e-6f) {
		fx /= len;
		fy /= len;
		fz /= len;
	}
	len = sqrtf(ux * ux + uy * uy + uz * uz);
	if (len > 1e-6f) {
		ux /= len;
		uy /= len;
		uz /= len;
	}
	*eye = (guVector){s[0], s[1], s[2]};
	at->x = s[0] + fx;
	at->y = s[1] + fy;
	at->z = s[2] + fz;
	*upv = (guVector){ux, uy, uz};
	return 1;
}

static void load_fly(void)
{
	const u8 *p = flypath_bin;
	const u8 *end = flypath_bin + flypath_bin_size;
	u32 magic;

	magic = rd_u32(&p, end);
	fly_n = rd_u32(&p, end);
	fly_dt = rd_f32(&p, end);
	fly_origin = rd_f32(&p, end);
	if (magic != PATH_MAGIC || fly_n < 2 || fly_n > (size_t)(end-p)/29 || fly_dt <= 0)
		return;
	fly = p;
	fly_cuts = p + fly_n*28;
	SYS_Report("mesh-frame: %u movie camera frames, source preroll %.1f\n", fly_n, fly_origin);
}

static void load_balls(void)
{
	const u8 *p = balls_bin;
	const u8 *end = balls_bin + balls_bin_size;
	u32 magic, vcount, icount, i, dl_cap, used, tight_bytes;
	void *dl, *tight;

	magic = rd_u32(&p, end);
	if (magic != BALL_MAGIC)
		return;
	vcount = rd_u32(&p, end);
	icount = rd_u32(&p, end);
	ball_n = rd_u32(&p, end);
	ball_ns = rd_u32(&p, end);
	ball_c[0] = rd_f32(&p, end);
	ball_c[1] = rd_f32(&p, end);
	ball_c[2] = rd_f32(&p, end);
	ball_dt = rd_f32(&p, end);
	ball_scale = rd_f32(&p, end);
	if (vcount == 0 || vcount > 65535 || icount < 3 || icount % 3 != 0 ||
	    ball_n == 0 || ball_ns < 2 || ball_scale < 1.0f)
		goto fail;
	ball_pos = memalign(32, (vcount * 6u + 31u) & ~31u);
	ball_nrm = memalign(32, (vcount * 6u + 31u) & ~31u);
	if (!ball_pos || !ball_nrm)
		goto fail;
	for (i = 0; i < vcount; i++) {
		ball_pos[i * 3 + 0] = q_pos(rd_f32(&p, end) - ball_c[0]);
		ball_pos[i * 3 + 1] = q_pos(rd_f32(&p, end) - ball_c[1]);
		ball_pos[i * 3 + 2] = q_pos(rd_f32(&p, end) - ball_c[2]);
		ball_nrm[i * 3 + 0] = q_nrm(rd_f32(&p, end));
		ball_nrm[i * 3 + 1] = q_nrm(rd_f32(&p, end));
		ball_nrm[i * 3 + 2] = q_nrm(rd_f32(&p, end));
	}
	DCFlushRange(ball_pos, (vcount * 6u + 31u) & ~31u);
	DCFlushRange(ball_nrm, (vcount * 6u + 31u) & ~31u);
	dl_cap = icount * 8u + 128u;
	dl = memalign(32, dl_cap);
	if (!dl)
		goto fail;
	memset(dl, 0, dl_cap);
	DCInvalidateRange(dl, dl_cap);
	GX_SetArray(GX_VA_POS, ball_pos, 6);
	GX_SetArray(GX_VA_NRM, ball_nrm, 6);
	GX_SetVtxDesc(GX_VA_PTNMTXIDX, GX_DIRECT);
	GX_BeginDispList(dl, dl_cap);
	GX_Begin(GX_TRIANGLES, GX_VTXFMT0, icount);
	for (i = 0; i < icount; i++) {
		u16 ix = rd_u16(&p, end);

		GX_MatrixIndex1x8(ball_nrm[ix*3+2] < 0 ? GX_PNMTX1 : GX_PNMTX0);
		GX_Position1x16(ix);
		GX_Normal1x16(ix);
	}
	GX_End();
	used = GX_EndDispList();
	GX_SetVtxDesc(GX_VA_PTNMTXIDX, GX_NONE);
	if (used == 0)
		goto fail;
	tight_bytes = (used + 31u) & ~31u;
	tight = memalign(32, tight_bytes);
	if (!tight)
		goto fail;
	memcpy(tight, dl, used);
	DCFlushRange(tight, tight_bytes);
	free(dl);
	ball_dl = tight;
	ball_dl_bytes = used;
	if (icount & 1u)
		p += 2; /* Exporter aligns the track table after the indices. */
	visibility_stride = (ball_ns+7)/8;
	if (!visibility_stride || ball_n > (size_t)(end-p)/visibility_stride)
		goto fail;
	ball_visibility = p;
	p += ball_n*visibility_stride;
	blocks_per_ball = (ball_ns + 15u) / 16u;
	if (blocks_per_ball == 0 || ball_n > (size_t)(end - p) / 2u / blocks_per_ball)
		goto fail;
	ball_blocks = p;
	ball_xyz = p + ball_n * blocks_per_ball * 2u;
	for (i = 0; i < ball_n * blocks_per_ball; ++i)
		if ((u16)rd_s16_be(ball_blocks + i * 2u) >= (size_t)(end - ball_xyz) / 96u)
			goto fail;
	const u8 *env = ball_env_bin;
	u32 instances = rd_u32(&env, ball_env_end), maps = rd_u32(&env, ball_env_end);
	if (instances != ball_n || maps == 0 || maps > 8 || instances > (size_t)(ball_env_end-env)) goto fail;
	ball_env_slots = env;
	for (i = 0; i < instances; ++i) if (env[i] >= maps) goto fail;
	env = ball_env_bin + ((8+instances+31u)&~31u);
	if (env > ball_env_end || maps*3*4096u != (size_t)(ball_env_end-env)) goto fail;
	for (i = 0; i < maps; ++i) {
		for (unsigned mip = 0; mip < 3; ++mip) {
			GX_InitTexObj(&ball_env[i][mip], (void *)env, 32, 32, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
			GX_InitTexObjFilterMode(&ball_env[i][mip], GX_LINEAR, GX_LINEAR);
			env += 4096;
		}
	}
	visible_balls = calloc(instances, sizeof(*visible_balls));
	if (!visible_balls) goto fail;
	SYS_Report("mesh-frame: %u balls, %u samples, display list %u\n", ball_n, ball_ns, used);
	return;
fail:
	ball_n = 0;
	SYS_Report("mesh-frame: ball track rejected\n");
}

static const u8 *ball_sample(u32 ball, u32 sample)
{
	u32 slot = ball * blocks_per_ball + sample / 16u;
	u16 block = (u16)rd_s16_be(ball_blocks + slot * 2u);
	return ball_xyz + block * 96u + (sample % 16u) * 6u;
}

static int ball_visible_tick(u32 ball, u32 tick)
{
	return ball_visibility[ball*visibility_stride + tick/8] & (1u << (tick%8));
}

static int ball_visible(u32 ball, f32 song)
{
	u32 tick = (u32)clampf((song + fly_origin)*30, 0, ball_ns-1);
	return ball_visible_tick(ball, tick);
}

static void ball_center(u32 b, f32 song, f32 *x, f32 *y, f32 *z)
{
	f32 f = ball_dt > 0.0f ? (song + fly_origin) / ball_dt : 0.0f;
	f32 u, ax, ay, az, bx, by, bz;
	u32 i;
	const u8 *s0, *s1;

	if (f < 0.0f)
		f = 0.0f;
	if (f > (f32)(ball_ns - 1))
		f = (f32)(ball_ns - 1);
	i = (u32)f;
	u = f - (f32)i;
	s0 = ball_sample(b, i);
	u32 next = i + 1 < ball_ns ? i + 1 : i;
	s1 = ball_sample(b, next);
	/* Never blend an on-stage ball toward a hidden parking position. */
	if (!ball_visible_tick(b, i) && ball_visible_tick(b, next))
		u = 1;
	else if (!ball_visible_tick(b, next))
		u = 0;
	ax = (f32)rd_s16_be(s0) / ball_scale;
	ay = (f32)rd_s16_be(s0 + 2) / ball_scale;
	az = (f32)rd_s16_be(s0 + 4) / ball_scale;
	bx = (f32)rd_s16_be(s1) / ball_scale;
	by = (f32)rd_s16_be(s1 + 2) / ball_scale;
	bz = (f32)rd_s16_be(s1 + 4) / ball_scale;
	*x = ax + (bx - ax) * u;
	*y = ay + (by - ay) * u;
	*z = az + (bz - az) * u;
}

static void restore_mesh_tev(void);

/* The original ball shader broadens both specular lobes as blur grows. */
static void ball_highlights(const guVector *eye, const guVector *lights,
	const guVector *directions, const GXColor *colors, f32 blur, f32 fade)
{
	f32 best[2] = {0, 0};
	guVector toward[2] = {{0,0,1},{0,0,1}};
	GXColor color[2] = {{0,0,0,255},{0,0,0,255}};
	for (u32 j = 0; j < lite_n && j < 7; ++j) {
		guVector to;
		guVecSub(&lights[j], eye, &to);
		f32 dist2 = guVecDotProduct(&to, &to);
		if (dist2 < 1e-6f) continue;
		guVecScale(&to, &to, 1/sqrtf(dist2));
		f32 cone = -guVecDotProduct(&to, &directions[j]);
		f32 cutoff = cosf(lites[j].cone*(M_PI/180.f));
		f32 gain = clampf((cone-cutoff)/fmaxf(.001f, 1-cutoff), 0, 1);
		f32 energy = gain*(colors[j].r+colors[j].g+colors[j].b);
		if (energy <= best[1]) continue;
		int slot = energy > best[0] ? 0 : 1;
		if (slot == 0) {
			best[1] = best[0]; toward[1] = toward[0]; color[1] = color[0];
		}
		best[slot] = energy;
		toward[slot] = to;
		color[slot] = scale_rgb(colors[j].r, colors[j].g, colors[j].b,
		                       gain*fade*(2-1.2f*blur)*(1-0.12f*blur));
	}
	guVector view_dir = {-eye->x,-eye->y,-eye->z};
	if (guVecDotProduct(&view_dir,&view_dir) > 1e-6f) guVecNormalize(&view_dir);
	for (unsigned j = 0; j < 2; ++j) {
		guVector half;
		guVecAdd(&toward[j], &view_dir, &half);
		if (guVecDotProduct(&half,&half) > 1e-6f) guVecNormalize(&half);
		GXLightObj spec;
		GX_InitSpecularDirHA(&spec, -toward[j].x, -toward[j].y, -toward[j].z,
		                     half.x, half.y, half.z);
		GX_InitLightShininess(&spec, (16-15*blur)*(1+8*blur));
		GX_InitLightColor(&spec, color[j]);
		GX_LoadLightObj(&spec, j ? GX_LIGHT7 : GX_LIGHT1);
	}
}

static void draw_balls(Mtx view, f32 song, f32 fade)
{
	if (!ball_n || !ball_dl) return;
	u32 count = 0;
	u32 tick = (u32)clampf((song + fly_origin)/ball_dt, 0, ball_ns-1);
	for (u32 b = 0; b < ball_n; ++b) {
		if (!ball_visible(b, song)) continue;
		guVector pos;
		ball_center(b, song, &pos.x, &pos.y, &pos.z);
		struct visible_ball ball = {.id = b};
		guVecMultiply(view, &pos, &ball.eye);
		/* Use the velocity of the segment containing the rendered center.
		 * A backward shutter chord can cross a bounce and cancel both velocities. */
		if (tick+1 < ball_ns && ball_visible_tick(b,tick+1)) {
			const u8 *a=ball_sample(b,tick), *next=ball_sample(b,tick+1);
			guVector step={(rd_s16_be(next)-rd_s16_be(a))/ball_scale,
				(rd_s16_be(next+2)-rd_s16_be(a+2))/ball_scale,
				(rd_s16_be(next+4)-rd_s16_be(a+4))/ball_scale};
			guVecMultiplySR(view, &step, &ball.motion);
		}
		u32 j = count++;
		while (j && visible_balls[j-1].eye.z > ball.eye.z) {
			visible_balls[j] = visible_balls[j-1];
			--j;
		}
		visible_balls[j] = ball;
	}
	restore_mesh_tev();
	GX_SetVtxDesc(GX_VA_PTNMTXIDX, GX_DIRECT);
	GX_SetArray(GX_VA_POS, ball_pos, 6);
	GX_SetArray(GX_VA_NRM, ball_nrm, 6);
	GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(170, 170, 170, fade));
	GX_SetTevKColor(GX_KCOLOR0, scale_rgb(120, 120, 120, fade));
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_NRM, GX_TEXMTX1);
	GX_SetNumTevStages(4);
	GX_SetTevOrder(GX_TEVSTAGE2, GX_TEXCOORD0, GX_TEXMAP3, GX_COLORNULL);
	GX_SetTevKColorSel(GX_TEVSTAGE2, GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE2, GX_TEV_KASEL_K2_A);
	GX_SetTevAlphaIn(GX_TEVSTAGE2, GX_CA_APREV, GX_CA_TEXA, GX_CA_KONST, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevOrder(GX_TEVSTAGE3, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE3, GX_TEV_KASEL_K3_A);
	GX_SetTevAlphaIn(GX_TEVSTAGE3, GX_CA_ZERO, GX_CA_APREV, GX_CA_KONST, GX_CA_ZERO);
	GX_SetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
	/* The ATI sphere is wound counterclockwise on its exterior; GX
	 * labels the opposite winding as front-facing. Keep the lit cap. */
	GX_SetCullMode(GX_CULL_FRONT);
	guVector lights[7], directions[7];
	GXColor colors[7];
	for (u32 j = 0; j < lite_n && j < 7; ++j) {
		guVector at = {lites[j].x,lites[j].y,lites[j].z};
		guVector dir = {lites[j].dx,lites[j].dy,lites[j].dz};
		guVecMultiply(view, &at, &lights[j]);
		guVecMultiplySR(view, &dir, &directions[j]);
		light_rgb(j,song,&colors[j].r,&colors[j].g,&colors[j].b);
	}
	GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT0 | GX_LIGHT2 | GX_LIGHT3 | GX_LIGHT4 | GX_LIGHT5 | GX_LIGHT6, GX_DF_CLAMP, GX_AF_SPOT);
	GX_SetChanCtrl(GX_COLOR1A1, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT1 | GX_LIGHT7, GX_DF_NONE, GX_AF_SPEC);
	for (u32 i = 0; i < count; ++i) {
		const struct visible_ball *ball = &visible_balls[i];
		guVector axis = ball->motion, up = {0,1,0}, right;
		f32 speed2 = guVecDotProduct(&axis, &axis);
		if (speed2 < 1e-8f) axis = (guVector){0,0,1};
		else guVecNormalize(&axis);
		if (fabsf(axis.y) > .99f) up = (guVector){1,0,0};
		guVecCross(&up, &axis, &right);
		guVecNormalize(&right);
		guVecCross(&axis, &right, &up);
		Mtx model = {{right.x,up.x,axis.x,ball->eye.x},
		             {right.y,up.y,axis.y,ball->eye.y},
		             {right.z,up.z,axis.z,ball->eye.z}};
		GX_LoadPosMtxImm(model, GX_PNMTX0);
		GX_LoadNrmMtxImm(model, GX_PNMTX0);
		GX_LoadNrmMtxImm(model, GX_PNMTX1);
		reflection_matrix(model);
		model[0][3] -= .5f*ball->motion.x;
		model[1][3] -= .5f*ball->motion.y;
		model[2][3] -= .5f*ball->motion.z;
		GX_LoadPosMtxImm(model, GX_PNMTX1);
		f32 eye2 = guVecDotProduct(&ball->eye, &ball->eye);
		f32 radial = guVecDotProduct(&ball->motion, &ball->eye);
		f32 lateral = sqrtf(fmaxf(0, speed2-radial*radial/fmaxf(eye2, 1e-8f)));
		f32 blur = 1 - 1/(1+.5f*lateral);
		ball_highlights(&ball->eye, lights, directions, colors, blur, fade);
		GXColor reflection = scale_rgb(255,255,255,fade);
		reflection.a = scale_u8(255, fminf(1, 2*blur));
		GX_SetTevKColor(GX_KCOLOR2, reflection);
		GX_SetTevKColor(GX_KCOLOR3, (GXColor){0,0,0,scale_u8(255, fminf(1,2-2*blur))});
		unsigned mip = (unsigned)fminf(2, floorf(blur*2.5f+.5f));
		GX_LoadTexObj(&ball_env[ball_env_slots[ball->id]][mip], GX_TEXMAP3);
		GX_CallDispList(ball_dl, ball_dl_bytes);
	}
	GX_SetChanCtrl(GX_COLOR1A1, GX_ENABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHT1, GX_DF_NONE, GX_AF_SPEC);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetVtxDesc(GX_VA_PTNMTXIDX, GX_NONE);
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
}

/* Planar shadows on the wood floor. GX has no stencil, so the floor uses
 * a baked footprint for static casters under the west spotlight. Moving
 * balls and cymbals project onto the same receiver during playback. */
#define SHADOW_Y 10.60f
#define SH_CELL 2.0f
#define SH_X0 (-336.0f)
#define SH_Z0 (-80.0f)
#define SH_NX 224
#define SH_NZ 180
#define SH_SEG 8

static u8 floor_shadow[SH_NX*SH_NZ] ATTRIBUTE_ALIGN(32);
static GXTexObj floor_shadow_tex;
static u32 sh_nquad;

static void shadow_light(f32 *lx, f32 *ly, f32 *lz)
{
	/* Same red spot the hardware key uses, so the live ball discs
	 * agree with the baked pipe footprint. */
	*lx = -192.9f;
	*ly = 113.7f;
	*lz = 39.0f;
}

static int shadow_project(f32 x, f32 y, f32 z, f32 ymin, f32 ymax, f32 *ox, f32 *oz, f32 *scale)
{
	f32 lx, ly, lz, dy, t;

	if (y < ymin || y > ymax)
		return 0;
	shadow_light(&lx, &ly, &lz);
	dy = y - ly;
	if (dy > -1.0f)
		return 0;
	t = (SHADOW_Y - ly) / dy;
	if (t < 1.0f)
		return 0;
	*ox = lx + t * (x - lx);
	*oz = lz + t * (z - lz);
	if (scale)
		*scale = t;
	return 1;
}

#define SHADOW_MAGIC 0x53485232u

static void load_shadow(void)
{
	const u8 *p = shadow_bin;
	const u8 *end = shadow_bin_end;
	u32 magic, n, i;

	magic = rd_u32(&p, end);
	n = rd_u32(&p, end);
	if (magic != SHADOW_MAGIC || n > (size_t)(end - p)/3)
		return;
	for (i = 0; i < n; ++i)
		if (p[i*3]+p[i*3+2] > SH_NX || p[i*3+1] >= SH_NZ)
			return;
	/* Keep the original occupancy, but filter across neighboring cells at
	 * draw time so their two-unit grid never shows up as square steps. */
	for (i = 0; i < n; ++i) {
		unsigned y = p[i*3+1], start = p[i*3], stop = start+p[i*3+2];
		for (unsigned x = start; x < stop; ++x)
			floor_shadow[((y/4)*(SH_NX/8)+x/8)*32+(y%4)*8+x%8] = 255;
	}
	DCFlushRange(floor_shadow,sizeof(floor_shadow));
	GX_InitTexObj(&floor_shadow_tex,floor_shadow,SH_NX,SH_NZ,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObjFilterMode(&floor_shadow_tex,GX_LINEAR,GX_LINEAR);
	sh_nquad = n;
	SYS_Report("mesh-frame: floor shadow %u quads\n", sh_nquad);
}

#define CYMBAL_RIM 12
#define KIT_LX 3.58f
#define KIT_LY 204.31f
#define KIT_LZ 205.13f

struct cymbal_shadow {
	guVector rest[CYMBAL_RIM], world[CYMBAL_RIM];
	u32 part;
};
static struct cymbal_shadow cymbal_shadows[8];
static u32 cymbal_count;

static void draw_cymbal_shadows(f32 fade)
{
	/* Project the posed rim from the percussion spotlight onto the floor. */
	const guVector lamp = {3.58f, 204.31f, 205.13f};
	GX_SetTevKColor(GX_KCOLOR0, (GXColor){0, 0, 0, (u8)(70 * fade)});
	for (u32 i = 0; i < cymbal_count; ++i) {
		guVector projected[CYMBAL_RIM];
		unsigned j;
		for (j = 0; j < CYMBAL_RIM; ++j) {
			guVector v = cymbal_shadows[i].world[j];
			if (v.y <= SHADOW_Y || v.y >= lamp.y - 1) break;
			f32 t = (lamp.y - SHADOW_Y)/(lamp.y - v.y);
			projected[j].x = lamp.x + (v.x - lamp.x)*t;
			projected[j].z = lamp.z + (v.z - lamp.z)*t;
			if (projected[j].x < SH_X0 || projected[j].x >= SH_X0 + SH_NX*SH_CELL ||
			    projected[j].z < SH_Z0 || projected[j].z >= SH_Z0 + SH_NZ*SH_CELL) break;
		}
		if (j != CYMBAL_RIM) continue;
		GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT2, CYMBAL_RIM);
		for (j = 0; j < CYMBAL_RIM; ++j)
			GX_Position3f32(projected[j].x, SHADOW_Y, projected[j].z);
		GX_End();
	}
}

static void draw_shadows(Mtx view, f32 song, f32 fade)
{
	u32 b, n, k;
	u8 alpha;
	static const f32 cs[SH_SEG] = {
		1.0f, 0.70710678f, 0.0f, -0.70710678f,
		-1.0f, -0.70710678f, 0.0f, 0.70710678f
	};
	static const f32 sn[SH_SEG] = {
		0.0f, 0.70710678f, 1.0f, 0.70710678f,
		0.0f, -0.70710678f, -1.0f, -0.70710678f
	};

	if (fade <= 0.02f)
		return;
	n = 0;
	if (ball_n) {
		for (b = 0; b < ball_n; b++) {
			f32 x, y, z, ox, oz, sc;

			if (!ball_visible(b, song))
				continue;
			ball_center(b, song, &x, &y, &z);
			if (shadow_project(x, y, z, SHADOW_Y + 0.3f, 160.0f, &ox, &oz, &sc) &&
			    ox >= SH_X0 && oz >= SH_Z0 &&
			    ox < SH_X0 + SH_NX * SH_CELL && oz < SH_Z0 + SH_NZ * SH_CELL)
				n++;
		}
	}
	if (!sh_nquad && !cymbal_count && n == 0)
		return;
	alpha = (u8)(100.0f * fade);
	GX_LoadPosMtxImm(view, GX_PNMTX0);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetNumTexGens(0);
	GX_SetNumTevStages(1);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevKColor(GX_KCOLOR0, (GXColor){0, 0, 0, alpha});
	GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K0);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_K0_A);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
	GX_SetCullMode(GX_CULL_NONE);
	if (sh_nquad) {
		GX_LoadTexObj(&floor_shadow_tex,GX_TEXMAP0);
		GX_SetNumTexGens(1);
		GX_SetTexCoordGen(GX_TEXCOORD0,GX_TG_MTX2x4,GX_TG_TEX0,GX_IDENTITY);
		GX_SetVtxDesc(GX_VA_TEX0,GX_DIRECT);
		GX_SetVtxAttrFmt(GX_VTXFMT2,GX_VA_TEX0,GX_TEX_ST,GX_U8,0);
		GX_SetTevOrder(GX_TEVSTAGE0,GX_TEXCOORD0,GX_TEXMAP0,GX_COLORNULL);
		GX_SetTevAlphaIn(GX_TEVSTAGE0,GX_CA_ZERO,GX_CA_TEXA,GX_CA_KONST,GX_CA_ZERO);
		GX_Begin(GX_QUADS,GX_VTXFMT2,4);
		for (unsigned corner=0; corner<4; ++corner) {
			u8 u = corner==1 || corner==2, v = corner>=2;
			GX_Position3f32(SH_X0+u*SH_NX*SH_CELL,SHADOW_Y,SH_Z0+v*SH_NZ*SH_CELL);
			GX_TexCoord2u8(u,v);
		}
		GX_End();
		GX_SetVtxDesc(GX_VA_TEX0,GX_NONE);
		GX_SetNumTexGens(0);
		GX_SetTevOrder(GX_TEVSTAGE0,GX_TEXCOORDNULL,GX_TEXMAP_NULL,GX_COLORNULL);
		GX_SetTevAlphaIn(GX_TEVSTAGE0,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_KONST);
	}
	draw_cymbal_shadows(fade);
	if (n) {
		/* Interpolate opacity to a transparent rim on each moving shadow. */
		GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
		GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
		GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
		GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA);
		GX_Begin(GX_TRIANGLES, GX_VTXFMT2, n * SH_SEG * 3u);
		for (b = 0; b < ball_n; b++) {
			f32 x, y, z, ox, oz, sc, rad;

			if (!ball_visible(b, song))
				continue;
			ball_center(b, song, &x, &y, &z);
			if (!shadow_project(x, y, z, SHADOW_Y + 0.3f, 160.0f, &ox, &oz, &sc))
				continue;
			if (ox < SH_X0 || oz < SH_Z0 ||
			    ox >= SH_X0 + SH_NX * SH_CELL || oz >= SH_Z0 + SH_NZ * SH_CELL)
				continue;
			rad = 1.263f * sc;
			if (rad > 6.5f)
				rad = 6.5f;
			/* The source sphere casts an ellipse along an oblique light ray. */
			f32 lx, ly, lz;
			shadow_light(&lx, &ly, &lz);
			f32 dx = x-lx, dz = z-lz, distance = hypotf(dx, dz);
			f32 ux = distance > 0 ? dx/distance : 1;
			f32 uz = distance > 0 ? dz/distance : 0;
			f32 major = fminf(9.f, rad*hypotf(1.f, distance/(ly-y)));
			f32 rim_x[SH_SEG], rim_z[SH_SEG];
			for (k = 0; k < SH_SEG; ++k) {
				rim_x[k] = ox + major*cs[k]*ux - rad*sn[k]*uz;
				rim_z[k] = oz + major*cs[k]*uz + rad*sn[k]*ux;
			}
			for (k = 0; k < SH_SEG; k++) {
				u32 k1 = (k + 1) % SH_SEG;

				GX_Position3f32(ox, SHADOW_Y, oz);
				GX_Color4u8(0, 0, 0, alpha);
				GX_Position3f32(rim_x[k], SHADOW_Y, rim_z[k]);
				GX_Color4u8(0, 0, 0, 0);
				GX_Position3f32(rim_x[k1], SHADOW_Y, rim_z[k1]);
				GX_Color4u8(0, 0, 0, 0);
			}
		}
		GX_End();
		GX_SetVtxDesc(GX_VA_CLR0, GX_NONE);
		GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
			GX_LIGHT0 | GX_LIGHT2 | GX_LIGHT3 | GX_LIGHT4 | GX_LIGHT5 | GX_LIGHT6 | GX_LIGHT7, GX_DF_CLAMP, GX_AF_SPOT);
	}
	GX_SetBlendMode(GX_BM_NONE, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
}

/* Ball shadows follow the animated spotlight cones onto the rear panel. */
static void draw_wall_ball_shadows(Mtx view, f32 song, f32 fade)
{
	const f32 wall = -47.15f;
	static const f32 circle[9][2] = {{1,0},{.7071f,.7071f},{0,1},{-.7071f,.7071f},
		{-1,0},{-.7071f,-.7071f},{0,-1},{.7071f,-.7071f},{1,0}};
	GX_LoadPosMtxImm(view, GX_PNMTX0);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	GX_SetVtxAttrFmt(GX_VTXFMT2, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetNumTexGens(0);
	GX_SetNumTevStages(1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
	for (u32 j=0; j<lite_n && j<7; ++j) {
		u8 r,g,b;
		light_rgb(j,song,&r,&g,&b);
		f32 cutoff = cosf(lites[j].cone*(M_PI/180.f));
		for (u32 id=0; id<ball_n; ++id) {
			if (!ball_visible(id,song)) continue;
			guVector pos;
			ball_center(id,song,&pos.x,&pos.y,&pos.z);
			f32 dx=pos.x-lites[j].x, dy=pos.y-lites[j].y, dz=pos.z-lites[j].z;
			if (pos.z <= wall || dz >= -1) continue;
			f32 distance=sqrtf(dx*dx+dy*dy+dz*dz);
			f32 cosine=(dx*lites[j].dx+dy*lites[j].dy+dz*lites[j].dz)/distance;
			if (cosine <= cutoff) continue;
			f32 t=(wall-lites[j].z)/dz;
			f32 x=lites[j].x+t*dx, y=lites[j].y+t*dy;
			f32 radius=1.263f*t, major=radius*distance/(-dz);
			if (x-major < -310 || x+major > 78 || y-major < 10 || y+major > 232) continue;
			f32 length=hypotf(dx,dy);
			f32 ux=length>0 ? dx/length : 1, uy=length>0 ? dy/length : 0;
			u8 alpha=scale_u8((r+2u*g+b)/4u, fade*(cosine-cutoff)/(1-cutoff)*1.12f);
			if (!alpha) continue;
			GX_Begin(GX_TRIANGLEFAN, GX_VTXFMT2, 10);
			GX_Position3f32(x,y,wall); GX_Color4u8(0,0,0,alpha);
			for (unsigned k=0; k<9; ++k) {
				f32 a=major*circle[k][0], b=radius*circle[k][1];
				GX_Position3f32(x+ux*a-uy*b, y+uy*a+ux*b, wall);
				GX_Color4u8(0,0,0,alpha/3);
			}
			GX_End();
		}
	}
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
}

#define ROOM_MAGIC 0x524F4F4Du
#define LITE_MAGIC 0x4C495445u
#define ROOM_MAX_TEX 20
#define ROOM_MAX_PARTS 192

struct kit_receiver {
	Mtx local;
	u16 outline[CYMBAL_RIM];
};

struct mesh_part {
	struct kit_receiver *receiver;
	u8 percussion;
	u8 crash;
	u32 pose;
	u32 slot;
	u32 vcount;
	const s16 *xyz;
	const void *dl;
	u32 dl_bytes;
};

static u8 room_palette[256][4] ATTRIBUTE_ALIGN(32);
static struct {
	const u8 *normals, *uvs;
} room_arrays[ROOM_MAX_PARTS];
static u8 room_split_arrays;
/* Test option: positive WALL_LOD_BIAS softens room textures (mip level bias). */
#ifndef WALL_LOD_BIAS
#define WALL_LOD_BIAS 0
#endif

static GXTexObj room_tex[ROOM_MAX_TEX] ATTRIBUTE_ALIGN(32);
static u32 room_ntex, room_nparts;
static struct mesh_part room_parts[ROOM_MAX_PARTS];

/* Drum heads, cymbal color, and the pipe map on the instrument shells. */
#define SURF_MAX_TEX 8
#define SURF_MAX_PARTS 256
static GXTexObj surf_tex[SURF_MAX_TEX] ATTRIBUTE_ALIGN(32);
static u32 surf_ntex, surf_nparts;
static struct mesh_part surf_parts[SURF_MAX_PARTS];
static struct kit_receiver kit_receivers[32];

static const u8 *align32(const u8 *p)
{
	uintptr_t a = (uintptr_t)p;

	return p + ((32u - (a & 31u)) & 31u);
}

static void load_lights(void)
{
	const u8 *p = lights_bin;
	const u8 *end = lights_bin_end;
	u32 magic, i, k;

	magic = rd_u32(&p, end);
	lite_n = rd_u32(&p, end);
	lite_keys = rd_u32(&p, end);
	lite_step = rd_f32(&p, end);
	if (magic != LITE_MAGIC || lite_n == 0 || lite_n > LITE_MAX || lite_keys < 2)
		goto fail;
	for (i = 0; i < lite_n; i++) {
		lites[i].x = rd_f32(&p, end);
		lites[i].y = rd_f32(&p, end);
		lites[i].z = rd_f32(&p, end);
		lites[i].dx = rd_f32(&p, end);
		lites[i].dy = rd_f32(&p, end);
		lites[i].dz = rd_f32(&p, end);
		lites[i].cone = rd_f32(&p, end);
		lites[i].range = rd_f32(&p, end);
		if ((size_t)(end - p) < 4)
			goto fail;
		lites[i].animated = p[0];
		lites[i].r = p[1];
		lites[i].g = p[2];
		lites[i].b = p[3];
		p += 4;
		lites[i].keys = NULL;
		if (lites[i].animated) {
			if ((size_t)(end - p) < lite_keys * 3u)
				goto fail;
			lites[i].keys = p;
			p += lite_keys * 3u;
		}
	}
	SYS_Report("mesh-frame: %u lights, %u keys, step %.3f\n", lite_n, lite_keys, lite_step);
	for (k = 0; k < lite_n && k < 4; k++)
		SYS_Report("mesh-frame: light %u pos %.1f %.1f %.1f rgb %u %u %u anim %u\n",
			k, lites[k].x, lites[k].y, lites[k].z, lites[k].r, lites[k].g, lites[k].b,
			lites[k].animated);
	return;
fail:
	lite_n = 0;
	SYS_Report("mesh-frame: light keys rejected\n");
}

static int load_bank(const u8 *bin, const u8 *end, GXTexObj *tex, u32 max_tex,
	struct mesh_part *parts, u32 max_parts, u32 *ntex_out, u32 *nparts_out,
	u8 wrap, const char *label)
{
	const u8 *p = bin;
	u32 magic, ntex, nparts, i, bytes;
	u16 pos_scale, uv_scale;
	u8 pos_frac, uv_frac;
	u32 stride = bin == room_bin ? 14u : 16u;

	magic = rd_u32(&p, end);
	int split = bin == room_bin && magic == 0x524F4F33u;
	if (bin == room_bin) room_split_arrays = split;
	if (split) stride = 6;
	pos_scale = rd_u16(&p, end);
	uv_scale = rd_u16(&p, end);
	ntex = rd_u32(&p, end);
	pos_frac = 0;
	uv_frac = 0;
	while (pos_scale > 1) {
		pos_scale >>= 1;
		pos_frac++;
	}
	while (uv_scale > 1) {
		uv_scale >>= 1;
		uv_frac++;
	}
	if ((!split && magic != (bin == room_bin ? 0x524F4F32u : ROOM_MAGIC)) || ntex == 0 || ntex > max_tex || pos_frac == 0)
		goto fail;
	for (i = 0; i < ntex; i++) {
		u16 w = rd_u16(&p, end);
		u16 h = rd_u16(&p, end);
		const u8 *texels;

		bytes = rd_u32(&p, end);
		p = align32(p);
		if (p > end || w < 8 || h < 8 || bytes < 32 || (size_t)(end - p) < bytes)
			goto fail;
		texels = p;
		p += bytes;
		u32 level_bytes = (u32)w*h/2, total = level_bytes;
		u16 mw = w, mh = h;
		u8 levels = 0;
		while (split && total < bytes && mw >= 16 && mh >= 16) {
			mw /= 2;
			mh /= 2;
			level_bytes = (u32)mw*mh/2;
			total += level_bytes;
			++levels;
		}
		if (split && total != bytes) goto fail;
		GX_InitTexObj(&tex[i], (void *)texels, w, h, GX_TF_CMPR, wrap, wrap, levels != 0);
		if (levels)
			GX_InitTexObjLOD(&tex[i], GX_LIN_MIP_LIN, GX_LINEAR, 0, levels, WALL_LOD_BIAS, GX_FALSE, GX_FALSE, GX_ANISO_1);
		else
			GX_InitTexObjFilterMode(&tex[i], GX_LINEAR, GX_LINEAR);
	}
	nparts = rd_u32(&p, end);
	if (nparts == 0 || nparts > max_parts)
		goto fail;
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_POS, GX_POS_XYZ, GX_S16, pos_frac);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_NRM, GX_NRM_XYZ, GX_S16, NRM_FRAC);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_TEX0, GX_TEX_ST, GX_S16, uv_frac);
	for (i = 0; i < nparts; i++) {
		s32 slot = (s32)rd_u32(&p, end);
		u32 vcount = rd_u32(&p, end);
		u32 dl_bytes = rd_u32(&p, end);
		u32 nnormal = split ? rd_u32(&p,end) : 0;
		u32 nuv = split ? rd_u32(&p,end) : 0;

		p = align32(p);
		parts[i].pose = (u32)slot >> 8;
		slot &= 255;
		parts[i].percussion = bin == surface_bin && (slot & 0x80);
		if (bin == surface_bin) {
			parts[i].crash = (slot >> 5) & 3;
			slot &= 0x1f;
		}
		if (p > end || (u32)slot >= ntex || vcount == 0 || dl_bytes < 32 ||
		    vcount > (size_t)(end - p) / stride)
			goto fail;
		parts[i].slot = (u32)slot;
		parts[i].vcount = vcount;
		parts[i].xyz = (const s16 *)p;
		if (bin == room_bin && !split) {
			room_arrays[i].normals = p + 6;
			room_arrays[i].uvs = p + 10;
		}
		p = align32(p + vcount * stride);
		if (split) {
			if (p > end || !nnormal || nnormal > (size_t)(end-p)/3) goto fail;
			room_arrays[i].normals = p;
			p = align32(p + nnormal*3);
			if (p > end || !nuv || nuv > (size_t)(end-p)/4) goto fail;
			room_arrays[i].uvs = p;
			p = align32(p + nuv*4);
		}
		if (p > end || (size_t)(end - p) < dl_bytes)
			goto fail;
		if (bin == room_bin) {
			const u8 *batch = p, *limit = p + dl_bytes;
			while (batch < limit) {
				if (limit-batch < 32) goto fail;
				const u8 *header = batch;
				u32 mask = rd_u32(&header, limit);
				u32 size = rd_u32(&header, limit);
				if (mask > (slot == 4 ? 511u : 255u) || size < 32 || (size & 31) ||
				    size > (size_t)(limit-batch-32)) goto fail;
				batch += 32 + size;
			}
		}
		parts[i].dl = p;
		parts[i].dl_bytes = dl_bytes;
		p += dl_bytes;
	}
	if (bin == room_bin) {
		if ((size_t)(end-p) < 1024) goto fail;
		/* The film has a cool indirect wash even beyond the spot cones. */
		for (unsigned c = 0; c < 256; ++c) {
			room_palette[c][0] = p[4*c];
			room_palette[c][1] = p[4*c+1] * 7u / 8u;
			room_palette[c][2] = (u8)clampf(p[4*c+2] + 34, 0, 255);
			room_palette[c][3] = 255;
		}
		DCFlushRange(room_palette, sizeof(room_palette));
	}
	*ntex_out = ntex;
	*nparts_out = nparts;
	bytes = (u32)(end - bin);
	DCFlushRange((void *)bin, (bytes + 31u) & ~31u);
	GX_InvalidateTexAll();
	SYS_Report("mesh-frame: %s %u textures, %u parts, pos frac %u uv frac %u\n",
		label, ntex, nparts, pos_frac, uv_frac);
	return 1;
fail:
	*ntex_out = 0;
	*nparts_out = 0;
	SYS_Report("mesh-frame: %s rejected\n", label);
	return 0;
}

static void load_room(void)
{
	load_bank(room_bin, room_bin_end, room_tex, ROOM_MAX_TEX, room_parts, ROOM_MAX_PARTS,
		&room_ntex, &room_nparts, GX_REPEAT, "room");
}

static void load_surface(void)
{
	/* The shaders clamp the base map. Repeating a drum head across a shell
	 * would tile the radial gradient. */
	load_bank(surface_bin, surface_bin_end, surf_tex, SURF_MAX_TEX, surf_parts,
		SURF_MAX_PARTS, &surf_ntex, &surf_nparts, GX_CLAMP, "surface");
	/* Record silhouette support vertices as seen from the drum lamp. Their
	 * bone matrices later move these points along with the instrument. */
	u32 receiver_count = 0;
	for (u32 i=0; i<surf_nparts; ++i) {
		struct mesh_part *part=&surf_parts[i];
		if (!part->percussion || receiver_count>=32) continue;
		part->receiver=&kit_receivers[receiver_count++];
		for (unsigned j=0; j<CYMBAL_RIM; ++j) {
			f32 a=2*M_PI*j/CYMBAL_RIM, dx=cosf(a), dy=sinf(a), best=-1e9f;
			for (u32 k=0;k<part->vcount;++k) {
				const s16 *v=part->xyz+8*k;
				f32 score=(dx*(v[0]/64.f-KIT_LX)+dy*(v[1]/64.f-KIT_LY))/(KIT_LZ-v[2]/64.f);
				if (score>best) {
					best=score;
					part->receiver->outline[j]=k;
				}
			}
		}
	}
	/* Slot zero is the cymbal color map. Select support vertices once. */
	for (u32 i = 0; i < surf_nparts && cymbal_count < 8; ++i) {
		const struct mesh_part *part = &surf_parts[i];
		if (part->slot != 0) continue;
		struct cymbal_shadow *caster = &cymbal_shadows[cymbal_count++];
		caster->part = i;
		for (unsigned j = 0; j < CYMBAL_RIM; ++j) {
			f32 angle = j * (2.0f*M_PI/CYMBAL_RIM);
			f32 dx = cosf(angle), dz = sinf(angle), best = -1e9f;
			for (u32 v = 0; v < part->vcount; ++v) {
				const s16 *p = part->xyz + v*8;
				f32 score = dx*p[0] + dz*p[2];
				if (score <= best) continue;
				best = score;
				caster->rest[j] = (guVector){p[0]/64.f, p[1]/64.f, p[2]/64.f};
			}
		}
	}

}

/* Walls stay in GX CMPR. With extended lighting the texture is multiplied
 * by the hardware N·L (the same four lights as the instruments) and the
 * world's overbright scale. Otherwise the old flat tint is the fallback. */
/* The object clips include ten seconds of preroll before the music. */
static void load_pose(Mtx view, u32 pose, f32 song, struct cymbal_shadow *caster, Mtx saved)
{
	const u8 *a = NULL, *b = NULL;
	f32 u = 0.0f;
	if (pose) {
		const u8 *p = bones_bin, *end = p + bones_bin_size;
		u32 tracks = rd_u32(&p, end);
		p += 8; /* Monorail instance count and bones per instance. */
		u32 index = pose - 1u;
		if (index < tracks && tracks <= (size_t)(end - p) / 8) {
			const u8 *entry = p + index * 8;
			u32 offset = rd_u32(&entry, end), count = rd_u32(&entry, end);
			const u8 *data = p + tracks * 8;
			if (offset <= (size_t)(end-data) && count && count <= (size_t)(end-data-offset)/16) {
				const u8 *keys = data + offset;
				f32 tick = (song + fly_origin) * 240;
				u32 lo = 0, hi = count;
				while (lo + 1 < hi) {
					u32 mid = lo + (hi-lo)/2;
					if ((u16)rd_s16_be(keys + mid*16) <= tick) lo = mid;
					else hi = mid;
				}
				a = keys + lo*16;
				b = hi < count ? keys + hi*16 : a;
				f32 ta = (u16)rd_s16_be(a), tb = (u16)rd_s16_be(b);
				u = tb > ta ? clampf((tick-ta)/(tb-ta), 0, 1) : 0;
				a += 2;
				b += 2;
			}
		}
	}
	if (a) {
		f32 values[7], dot = 0;
		for (unsigned k = 3; k < 7; ++k)
			dot += (f32)rd_s16_be(a + 2*k) * rd_s16_be(b + 2*k);
		for (unsigned k = 0; k < 7; ++k) {
			f32 x = rd_s16_be(a + 2*k), y = rd_s16_be(b + 2*k);
			if (k >= 3 && dot < 0) y = -y;
			values[k] = x + u * (y - x);
		}
		guQuaternion q = {values[3], values[4], values[5], values[6]};
		guQuatNormalize(&q, &q);
		Mtx local, model, normal;
		/* SA2 maps rest-space vertices into world space with q*v*q^-1. */
		local[0][0] = 1 - 2*(q.y*q.y + q.z*q.z);
		local[0][1] = 2*(q.x*q.y - q.w*q.z);
		local[0][2] = 2*(q.x*q.z + q.w*q.y);
		local[1][0] = 2*(q.x*q.y + q.w*q.z);
		local[1][1] = 1 - 2*(q.x*q.x + q.z*q.z);
		local[1][2] = 2*(q.y*q.z - q.w*q.x);
		local[2][0] = 2*(q.x*q.z - q.w*q.y);
		local[2][1] = 2*(q.y*q.z + q.w*q.x);
		local[2][2] = 1 - 2*(q.x*q.x + q.y*q.y);
		for (unsigned k = 0; k < 3; ++k)
			local[k][3] = values[k] / 32;
		if (saved) guMtxCopy(local,saved);
		if (caster)
			for (unsigned j = 0; j < CYMBAL_RIM; ++j)
				guVecMultiply(local, &caster->rest[j], &caster->world[j]);
		guMtxConcat(view, local, model);
		guMtxInvXpose(model, normal);
		reflection_matrix(normal);
		GX_LoadNrmMtxImm(normal, GX_PNMTX0);
		GX_LoadPosMtxImm(model, GX_PNMTX0);
	} else {
		if (saved) guMtxIdentity(saved);
		if (caster) memcpy(caster->world, caster->rest, sizeof(caster->world));
		reflection_matrix(view);
		GX_LoadNrmMtxImm(view, GX_PNMTX0);
		GX_LoadPosMtxImm(view, GX_PNMTX0);
	}
}

static f32 bar_glow_level(u32 pose, f32 song, f32 fade)
{
	const u8 *p = glow_bin, *end = p + glow_bin_size;
	u32 slots = rd_u32(&p, end);
	if (pose >= slots || slots > (size_t)(end-p)/8) return 0;
	const u8 *entry = p + pose*8;
	u32 offset = rd_u32(&entry, end), count = rd_u32(&entry, end);
	const u8 *bank = p + slots*8;
	if (!count || offset > (size_t)(end-bank) || count > (size_t)(end-bank-offset)/4) return 0;
	const u8 *keys = bank + offset;
	f32 tick = (song + fly_origin)*240;
	u32 lo = 0, hi = count;
	while (lo + 1 < hi) {
		u32 mid = lo + (hi-lo)/2;
		if ((u16)rd_s16_be(keys+mid*4) <= tick) lo = mid;
		else hi = mid;
	}
	const u8 *a = keys+lo*4, *b = hi < count ? keys+hi*4 : a;
	f32 ta = (u16)rd_s16_be(a), tb = (u16)rd_s16_be(b);
	f32 u = tb > ta ? clampf((tick-ta)/(tb-ta), 0, 1) : 0;
	return (a[2] + u*(b[2]-a[2]))*fade/255;
}

#define GLOW_SHELLS 6
struct glow_bar {
	u32 pose, stride, dl_bytes;
	const u8 *verts, *dl;
	u8 *shells;
};
static struct glow_bar glow_bars[AMSC_MAX_GROUPS];
static unsigned glow_count;

static void prepare_glow_bar(u32 pose, u32 count, const u8 *verts, const u8 *dl, u32 dl_bytes)
{
	u32 stride = (count*6 + 31u) & ~31u;
	u8 *shells = memalign(32, stride*GLOW_SHELLS);
	if (!shells) return;
	for (unsigned layer = 0; layer < GLOW_SHELLS; ++layer) {
		s16 *out = (s16 *)(shells + layer*stride);
		for (u32 i = 0; i < count; ++i) {
			const s16 *vertex = (const s16 *)(verts + 12*i);
			for (unsigned axis = 0; axis < 3; ++axis)
				out[i*3+axis] = q_pos(vertex[axis]/64.f +
					vertex[axis+3]/16384.f * (layer+1)*0.10f);
		}
	}
	DCFlushRange(shells, stride*GLOW_SHELLS);
	glow_bars[glow_count++] = (struct glow_bar){pose, stride, dl_bytes, verts, dl, shells};
}

static void draw_bar_glows(Mtx view, f32 song, f32 fade)
{
	restore_mesh_tev();
	GX_SetNumTevStages(1);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
	GX_SetBlendMode(GX_BM_BLEND, GX_BL_ONE, GX_BL_ONE, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
	for (unsigned i = 0; i < glow_count; ++i) {
		const struct glow_bar *bar = &glow_bars[i];
		f32 level = bar_glow_level(bar->pose, song, fade);
		if (level < 0.01f) continue;
		load_pose(view, bar->pose, song, NULL, NULL);
		GX_SetTevKColor(GX_KCOLOR0, scale_rgb(51, 51, 38, level));
		GX_SetArray(GX_VA_NRM, (void *)(bar->verts+6), 12);
		for (unsigned layer = 0; layer < GLOW_SHELLS; ++layer) {
			GX_SetArray(GX_VA_POS, bar->shells + layer*bar->stride, 6);
			GX_CallDispList((void *)bar->dl, bar->dl_bytes);
		}
	}
	GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
}

/* Resolve the front pipe-bank spotlight per pixel. The room walls contain
 * long triangles, so vertex lighting alone smears the edge across a panel.
 * Use the front lamp position and the measured pool on the rear wall. */
#define POOL_SIZE 128
extern const u8 front_pool_bin[];
static GXTexObj front_pool[2], back_wall_shadow, gold_wall_shadow;

/* Incident percussion light at the rear receiver, after caster occlusion. */
static u8 kit_wall_light[128*64] ATTRIBUTE_ALIGN(32);
static GXTexObj kit_wall_tex;

static void init_front_pool(void)
{
	for (unsigned i = 0; i < 2; ++i) {
		const u8 *pixels = front_pool_bin + 64 + i*POOL_SIZE*POOL_SIZE*4;
		GX_InitTexObj(&front_pool[i], (void *)pixels, POOL_SIZE, POOL_SIZE,
			GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
		GX_InitTexObjFilterMode(&front_pool[i], GX_LINEAR, GX_LINEAR);
	}
	const u8 *wall = front_pool_bin + 64 + 2*POOL_SIZE*POOL_SIZE*4;
	GX_InitTexObj(&back_wall_shadow, (void *)wall, 256, 128, GX_TF_IA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&back_wall_shadow, GX_LINEAR, GX_LINEAR);
	const u8 *gold_wall = wall + 256*128*2 + 256*128;
	GX_InitTexObj(&gold_wall_shadow, (void *)gold_wall, 256, 128, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_InitTexObjFilterMode(&gold_wall_shadow, GX_LINEAR, GX_LINEAR);
	const unsigned lamp = 3;
	f32 cutoff = cosf(lites[lamp].cone*M_PI/180.f);
	for (unsigned y=0; y<64; ++y) {
		for (unsigned x=0; x<128; ++x) {
			f32 dx=-312+(x+.5f)*392/128-lites[lamp].x;
			f32 dy=8+(y+.5f)*226/64-lites[lamp].y;
			f32 dz=-48-lites[lamp].z;
			f32 distance=sqrtf(dx*dx+dy*dy+dz*dz);
			f32 cosine=(dx*lites[lamp].dx+dy*lites[lamp].dy+dz*lites[lamp].dz)/distance;
			f32 incident=clampf((cosine-cutoff)/fmaxf(.001f,1-cutoff),0,1);
			/* The alpha plane already includes cone attenuation. */
			unsigned sx=2*x+1, sy=2*y+1;
			unsigned offset=((sy/4)*64+sx/4)*32+((sy%4)*4+sx%4)*2;
			f32 visible=fmaxf(0,incident-wall[offset]/255.f);
			/* The movie has a broad horizontal pool behind the kit. Its
			 * center and radii are measured in this receiver map's texels. */
			f32 horizontal=(x-46.5f)/6.4f, vertical=(y-15.f)/4.6f;
			f32 pool=1.42f*expf(-.5f*(horizontal*horizontal+vertical*vertical));
			kit_wall_light[((y/4)*16+x/8)*32+(y%4)*8+x%8]=scale_u8(255,visible*(-dz)/distance*pool);
		}
	}
	DCFlushRange(kit_wall_light,sizeof(kit_wall_light));
	GX_InitTexObj(&kit_wall_tex,kit_wall_light,128,64,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObjFilterMode(&kit_wall_tex,GX_LINEAR,GX_LINEAR);
}

static void apply_front_pool(f32 song)
{
	Mtx projection;
	memcpy(projection, front_pool_bin, sizeof(projection));
	u8 r, g, b;
	light_rgb(5, song, &r, &g, &b);
	GX_LoadTexMtxImm(projection, GX_TEXMTX2, GX_MTX3x4);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX3x4, GX_TG_POS, GX_TEXMTX2);
	GX_SetNumTevStages(3);
	GX_SetTevKColor(GX_KCOLOR1, (GXColor){r, r, r, 255});
	GX_SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_K1);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP2, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_HALF, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	GX_SetTevOrder(GX_TEVSTAGE2, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_CPREV, GX_CC_C0, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVPREV);
	for (u8 stage = GX_TEVSTAGE1; stage <= GX_TEVSTAGE2; ++stage) {
		GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
}

/* Rear wall receives independent shadows from the pipe and percussion lamps.
 * Keep the shaded wall in PREV while REG0 accumulates occluded light. */
static void configure_wall_shadows(f32 song, f32 fade)
{
	Mtx uv = {{1.f/392,0,0,312.f/392},{0,1.f/226,0,-8.f/226},{0,0,0,1}};
	GX_LoadTexMtxImm(uv, GX_TEXMTX3, GX_MTX2x4);
	GX_SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX3);
	GX_LoadTexObj(&back_wall_shadow, GX_TEXMAP4);
	/* Add the warm incident beam before the rear-wall occlusion passes. */
	u8 red,green,blue;
	light_rgb(5, song, &red, &green, &blue);
	GX_SetTevKColor(GX_KCOLOR0, scale_rgb(71,45,28,fade*red/255.f));
	GX_SetTevOrder(GX_TEVSTAGE3, GX_TEXCOORD1, GX_TEXMAP2, GX_COLORNULL);
	GX_SetTevKColorSel(GX_TEVSTAGE3, GX_TEV_KCSEL_K0);
	GX_SetTevColorIn(GX_TEVSTAGE3, GX_CC_ZERO, GX_CC_TEXA, GX_CC_KONST, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	for (unsigned i = 0; i < 2; ++i) {
		u8 r,g,b;
		light_rgb(i ? 3 : 5, song, &r, &g, &b);
		u8 strength = scale_u8((r*2u+g*3u+b)/6u, .42f);
		GX_SetTevKColor(i ? GX_KCOLOR3 : GX_KCOLOR2, (GXColor){strength,strength,strength,255});
		u8 stage = i ? GX_TEVSTAGE5 : GX_TEVSTAGE4;
		GX_SetTevOrder(stage, GX_TEXCOORD2, GX_TEXMAP4, GX_COLORNULL);
		GX_SetTevKColorSel(stage, i ? GX_TEV_KCSEL_K3 : GX_TEV_KCSEL_K2);
		GX_SetTevColorIn(stage, GX_CC_ZERO, i ? GX_CC_TEXA : GX_CC_TEXC, GX_CC_KONST,
		                 i ? GX_CC_C0 : GX_CC_ZERO);
		GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	}
	GX_SetTevOrder(GX_TEVSTAGE6, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE6, GX_CC_CPREV, GX_CC_ZERO, GX_CC_C0, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE6, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	light_rgb(3,song,&red,&green,&blue);
	/* GX scales a coordinate to one texture size. The 128x64 beam and
	 * 256x128 shadow mask need separate coordinates for the same projection. */
	GX_SetTexCoordGen(GX_TEXCOORD3,GX_TG_MTX2x4,GX_TG_POS,GX_TEXMTX3);
	GX_LoadTexObj(&kit_wall_tex,GX_TEXMAP6);
	GX_SetTevColor(GX_TEVREG1,scale_rgb((red+green)/2,green,(blue+green)/2,fade));
	GX_SetTevOrder(GX_TEVSTAGE7,GX_TEXCOORD3,GX_TEXMAP6,GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE7,GX_CC_ZERO,GX_CC_TEXC,GX_CC_C1,GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE7,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	/* The gold overhead lamp casts the pipe rack across the rear steel.
	 * The texture stores the unblocked warm return in RGB and occlusion in alpha. */
	light_rgb(1, song, &red, &green, &blue);
	GX_LoadTexObj(&gold_wall_shadow, GX_TEXMAP5);
	GX_SetTevColor(GX_TEVREG2, (GXColor){scale_u8(red, .35f), scale_u8(green, .55f),
	                                     scale_u8(blue, .34f), scale_u8(red, fade)});
	GX_SetTevOrder(GX_TEVSTAGE8, GX_TEXCOORD4, GX_TEXMAP5, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE8, GX_CC_ZERO, GX_CC_C2, GX_CC_TEXA, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE8, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
	GX_SetTevOrder(GX_TEVSTAGE9, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE9, GX_CC_CPREV, GX_CC_ZERO, GX_CC_C0, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE9, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevOrder(GX_TEVSTAGE10, GX_TEXCOORD4, GX_TEXMAP5, GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE10, GX_CC_ZERO, GX_CC_TEXC, GX_CC_A2, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE10, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	for (u8 stage = GX_TEVSTAGE3; stage <= GX_TEVSTAGE10; ++stage) {
		GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
		GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
}

/* Resolve the percussion spotlight on the wood using the original cone
 * direction. Multiplication by the wood texel keeps its grain visible. */
static GXTexObj floor_cone_tex;
static u8 floor_cone[64*64] ATTRIBUTE_ALIGN(32);

static void init_floor_cone(void)
{
	const unsigned lamp = 3;
	f32 cutoff = cosf(lites[lamp].cone*(M_PI/180.f));
	for (unsigned y=0; y<64; ++y) {
		for (unsigned x=0; x<64; ++x) {
			f32 dx = -336+(x+.5f)*448/64-lites[lamp].x;
			f32 dy = SHADOW_Y-lites[lamp].y;
			f32 dz = -80+(y+.5f)*360/64-lites[lamp].z;
			f32 cosine=(dx*lites[lamp].dx+dy*lites[lamp].dy+dz*lites[lamp].dz)
				/sqrtf(dx*dx+dy*dy+dz*dz);
			f32 level=clampf((cosine-cutoff)/fmaxf(.001f,1-cutoff),0,1);
			floor_cone[(y/4*8+x/8)*32+(y%4)*8+x%8]=scale_u8(chrome_bin[128*128*2+y*64+x],level);
		}
	}
	DCFlushRange(floor_cone,sizeof(floor_cone));
	GX_InitTexObj(&floor_cone_tex,floor_cone,64,64,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObjFilterMode(&floor_cone_tex,GX_LINEAR,GX_LINEAR);
}

static void apply_floor_cone(f32 song, f32 fade)
{
	Mtx uv={{1.f/448,0,0,336.f/448},{0,0,1.f/360,80.f/360},{0,0,0,1}};
	u8 r,g,b;
	light_rgb(3,song,&r,&g,&b);
	GX_LoadTexMtxImm(uv,GX_TEXMTX4,GX_MTX2x4);
	GX_SetTexCoordGen(GX_TEXCOORD3,GX_TG_MTX2x4,GX_TG_POS,GX_TEXMTX4);
	GX_SetNumTexGens(4);
	GX_LoadTexObj(&floor_cone_tex,GX_TEXMAP5);
	GX_SetTevKColor(GX_KCOLOR1,scale_rgb(152,146,127,fade*g/255.f));
	GX_SetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD3,GX_TEXMAP5,GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE1,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_ZERO);
	GX_SetTevOrder(GX_TEVSTAGE2,GX_TEXCOORD0,GX_TEXMAP0,GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE2,GX_CC_ZERO,GX_CC_TEXC,GX_CC_C0,GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE2,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
}

/* The two projective coordinates describe rays from the percussion lamp.
 * Store the nearest caster's world Z. GX compares it to each drum fragment. */
#define KIT_WIDTH 256
#define KIT_HEIGHT 128
#define KIT_U0 .60f
#define KIT_V0 1.14f
#define KIT_U_SCALE (1.f/.80f)
#define KIT_V_SCALE (1.f/.60f)
static u8 kit_depth[2][KIT_WIDTH*KIT_HEIGHT] ATTRIBUTE_ALIGN(32);
static u8 ball_shadow_depth[2][KIT_WIDTH*KIT_HEIGHT] ATTRIBUTE_ALIGN(32);
static GXTexObj ball_shadow_tex[2];
static u8 receiver_ramp[256*4] ATTRIBUTE_ALIGN(32);
static GXTexObj kit_map_tex[2], kit_ramp_tex;
static unsigned kit_buffer;

static void init_kit_maps(void)
{
	for (unsigned x=0; x<256; ++x)
		for (unsigned y=0; y<4; ++y)
			receiver_ramp[(x/8)*32 + y*8 + x%8] = x;
	DCFlushRange(receiver_ramp,sizeof(receiver_ramp));
	GX_InitTexObj(&kit_ramp_tex,receiver_ramp,256,4,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObjFilterMode(&kit_ramp_tex,GX_NEAR,GX_NEAR);
	for (unsigned i=0;i<2;++i) {
		GX_InitTexObj(&kit_map_tex[i],kit_depth[i],KIT_WIDTH,KIT_HEIGHT,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
		GX_InitTexObjFilterMode(&kit_map_tex[i],GX_LINEAR,GX_LINEAR);
		GX_InitTexObj(&ball_shadow_tex[i],ball_shadow_depth[i],KIT_WIDTH,KIT_HEIGHT,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
		GX_InitTexObjFilterMode(&ball_shadow_tex[i],GX_LINEAR,GX_LINEAR);
	}
}

static guVector kit_project(guVector p)
{
	f32 inv=1.f/(KIT_LZ-p.z);
	return (guVector){KIT_WIDTH*KIT_U_SCALE*((p.x-KIT_LX)*inv+KIT_U0),
		KIT_HEIGHT*KIT_V_SCALE*((p.y-KIT_LY)*inv+KIT_V0),p.z+64.f};
}

static void kit_triangle(guVector a, guVector b, guVector c, u8 *ball_map)
{
	f32 bx=b.x-a.x, by=b.y-a.y, cx=c.x-a.x, cy=c.y-a.y;
	f32 det=bx*cy-by*cx;
	if (fabsf(det)<.01f) return;
	f32 inv=1.f/det;
	int x0=(int)clampf(floorf(fminf(a.x,fminf(b.x,c.x))),1,KIT_WIDTH-1);
	int x1=(int)clampf(ceilf(fmaxf(a.x,fmaxf(b.x,c.x))),1,KIT_WIDTH-1);
	int y0=(int)clampf(floorf(fminf(a.y,fminf(b.y,c.y))),1,KIT_HEIGHT-1);
	int y1=(int)clampf(ceilf(fmaxf(a.y,fmaxf(b.y,c.y))),1,KIT_HEIGHT-1);
	for (int y=y0;y<y1;++y) for (int x=x0;x<x1;++x) {
		f32 dx=x+.5f-a.x,dy=y+.5f-a.y;
		f32 u=(dx*cy-dy*cx)*inv,v=(bx*dy-by*dx)*inv;
		if (u<0 || v<0 || u+v>1) continue;
		u8 depth=(u8)clampf(a.z+u*(b.z-a.z)+v*(c.z-a.z),0,255);
		unsigned offset=(y/4*(KIT_WIDTH/8)+x/8)*32+(y%4)*8+x%8;
		u8 *pixel=&kit_depth[kit_buffer][offset];
		if (ball_map && depth>ball_map[offset]) ball_map[offset]=depth;
		if (depth>*pixel) *pixel=depth;
	}
}

static void raster_kit_part(const struct mesh_part *part)
{
	guVector rim[CYMBAL_RIM];
	for (unsigned j=0;j<CYMBAL_RIM;++j) {
		const s16 *v=part->xyz+8*part->receiver->outline[j];
		guVector rest={v[0]/64.f,v[1]/64.f,v[2]/64.f}, world;
		guVecMultiply(part->receiver->local,&rest,&world);
		rim[j]=kit_project(world);
	}
	for (unsigned j=2;j<CYMBAL_RIM;++j)
		kit_triangle(rim[0],rim[j-1],rim[j],NULL);
}

static __attribute__((noinline)) void update_kit_map(f32 song)
{
	kit_buffer ^= 1;
	memset(ball_shadow_depth[kit_buffer],0,sizeof(ball_shadow_depth[0]));
	/* The static depth tiles follow the two wall shadow channels. */
	const u8 *static_depth = front_pool_bin + 64 + 2*POOL_SIZE*POOL_SIZE*4 + 256*128*2;
	memcpy(kit_depth[kit_buffer],static_depth,sizeof(kit_depth[0]));
	for (u32 i=0;i<cymbal_count;++i) {
		guVector *rim=cymbal_shadows[i].world;
		guVector a=kit_project(rim[0]),b=kit_project(rim[1]);
		for (unsigned j=2;j<CYMBAL_RIM;++j) {
			guVector c=kit_project(rim[j]);
			kit_triangle(a,b,c,NULL); b=c;
		}
	}
	for (u32 i=0;i<surf_nparts;++i)
		if (surf_parts[i].receiver && surf_parts[i].slot!=0)
			raster_kit_part(&surf_parts[i]);
	for (u32 i=0;i<ball_n;++i) {
		if (!ball_visible(i,song)) continue;
		guVector p;
		ball_center(i,song,&p.x,&p.y,&p.z);
		if (p.z < -10 || p.z > 125 || p.y<25 || p.y>170 || p.x < -90 || p.x>45) continue;
		guVector ray={p.x-KIT_LX,p.y-KIT_LY,p.z-KIT_LZ},up={0,1,0},u,v;
		guVecNormalize(&ray); guVecCross(&ray,&up,&u); guVecNormalize(&u);
		guVecCross(&ray,&u,&v);
		guVector center=kit_project(p),rim[8];
		for (unsigned j=0;j<8;++j) {
			f32 a=1.263f*cosf(j*M_PI/4),b=1.263f*sinf(j*M_PI/4);
			rim[j]=kit_project((guVector){p.x+a*u.x+b*v.x,p.y+a*u.y+b*v.y,p.z+a*u.z+b*v.z});
		}
		for (unsigned j=0;j<8;++j) kit_triangle(center,rim[j],rim[(j+1)%8],ball_shadow_depth[kit_buffer]);
	}
	DCFlushRange(ball_shadow_depth[kit_buffer],sizeof(ball_shadow_depth[0]));
	DCFlushRange(kit_depth[kit_buffer],sizeof(kit_depth[0]));
	GX_InvalidateTexAll();
}

static void draw_kit_shadows(Mtx view, f32 song, u8 strength)
{
	if (!strength) return;
	/* At NTSC cadence the ball shadow trails its sampled path by one field. */
	f32 ball_time = VIDEO_GetCurrentTvMode() == VI_PAL ? song : fmaxf(0.f, song - 1001.f/60000.f);
	update_kit_map(ball_time);
	GX_LoadTexObj(&kit_map_tex[kit_buffer],GX_TEXMAP5);
	GX_LoadTexObj(&kit_ramp_tex,GX_TEXMAP6);
	GX_SetNumTexGens(2);
	GX_SetTexCoordGen(GX_TEXCOORD0,GX_TG_MTX3x4,GX_TG_POS,GX_TEXMTX2);
	GX_SetTexCoordGen(GX_TEXCOORD1,GX_TG_MTX2x4,GX_TG_POS,GX_TEXMTX3);
	GX_SetNumTevStages(2);
	GX_SetTevOrder(GX_TEVSTAGE0,GX_TEXCOORD0,GX_TEXMAP5,GX_COLORNULL);
	GX_SetTevOp(GX_TEVSTAGE0,GX_REPLACE);
	GX_SetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD1,GX_TEXMAP6,GX_COLORNULL);
	/* Compare in RGB. Blend the resulting shadow amount against destination
	 * color directly, leaving unoccluded samples exactly unchanged. */
	u8 applied_strength = strength;
	GX_SetTevKColor(GX_KCOLOR2,(GXColor){strength,strength,strength,255});
	GX_SetTevKColorSel(GX_TEVSTAGE1,GX_TEV_KCSEL_K2);
	GX_SetTevColorIn(GX_TEVSTAGE1,GX_CC_CPREV,GX_CC_TEXC,GX_CC_KONST,GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE1,GX_TEV_COMP_R8_GT,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	GX_SetBlendMode(GX_BM_BLEND,GX_BL_ZERO,GX_BL_INVSRCCLR,GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE,GX_EQUAL,GX_FALSE);
	Mtx uv={{KIT_U_SCALE,0,-KIT_U0*KIT_U_SCALE,(KIT_U0*KIT_LZ-KIT_LX)*KIT_U_SCALE},
		{0,KIT_V_SCALE,-KIT_V0*KIT_V_SCALE,(KIT_V0*KIT_LZ-KIT_LY)*KIT_V_SCALE},
		{0,0,-1,KIT_LZ}};
	Mtx depth={{0,0,1.f/256,67.5f/256},{0,0,0,.5f},{0,0,0,1}};
	for (u32 i=0;i<surf_nparts;++i) {
		const struct mesh_part *p=&surf_parts[i];
		if (!p->receiver) continue;
		/* The bass head retains more fill under the percussion lamp. */
		u8 receiver_strength = p->slot == 3 ? (u8)(strength * .4f) : strength;
		if (receiver_strength != applied_strength) {
			GX_SetTevKColor(GX_KCOLOR2,(GXColor){receiver_strength,receiver_strength,receiver_strength,255});
			applied_strength = receiver_strength;
		}
		Mtx m;
		guMtxConcat(view,p->receiver->local,m); GX_LoadPosMtxImm(m,GX_PNMTX0);
		guMtxConcat(uv,p->receiver->local,m); GX_LoadTexMtxImm(m,GX_TEXMTX2,GX_MTX3x4);
		guMtxConcat(depth,p->receiver->local,m); GX_LoadTexMtxImm(m,GX_TEXMTX3,GX_MTX2x4);
		GX_SetArray(GX_VA_POS,(void *)p->xyz,16);
		GX_SetArray(GX_VA_NRM,(void *)(p->xyz+3),16);
		GX_SetArray(GX_VA_TEX0,(void *)(p->xyz+6),16);
		GX_CallDispList((void *)p->dl,p->dl_bytes);
		if (p->slot == 3) {
			/* Balls cast a darker moving spot than the broad kit shadow. */
			GX_LoadTexObj(&ball_shadow_tex[kit_buffer],GX_TEXMAP5);
			GX_SetTevKColor(GX_KCOLOR2,(GXColor){strength,strength,strength,255});
			GX_CallDispList((void *)p->dl,p->dl_bytes);
			GX_LoadTexObj(&kit_map_tex[kit_buffer],GX_TEXMAP5);
			applied_strength = strength;
		}
	}
	GX_SetBlendMode(GX_BM_NONE,GX_BL_ONE,GX_BL_ZERO,GX_LO_CLEAR);
	GX_SetZMode(GX_TRUE,GX_LEQUAL,GX_TRUE);
}

/* ATI's BaseSpec shader raises the reflected light cosine to power 64.
 * In half-vector space its central lobe is approximately exp(-128*angle²).
 * Sample in two tangent directions so round pipes retain a highlight
 * between vertices. */
static u8 pipe_lobe[2][32*32] ATTRIBUTE_ALIGN(32);
static GXTexObj pipe_lobe_tex[2];
static void init_pipe_lobe(void)
{
	for (unsigned i = 0; i < 2; ++i) {
		f32 exponent = i == 0 ? 128.f : 48.f;
		for (unsigned y=0; y<32; ++y) for (unsigned x=0; x<32; ++x) {
			f32 u=((x+.5f)/32-.5f)*.7f, v=((y+.5f)/32-.5f)*.7f;
			pipe_lobe[i][(y/4*4+x/8)*32+(y%4)*8+x%8]=scale_u8(255,expf(-exponent*(u*u+v*v)));
		}
		DCFlushRange(pipe_lobe[i],sizeof(pipe_lobe[i]));
		GX_InitTexObj(&pipe_lobe_tex[i],pipe_lobe[i],32,32,GX_TF_I8,GX_CLAMP,GX_CLAMP,GX_FALSE);
		GX_InitTexObjFilterMode(&pipe_lobe_tex[i],GX_LINEAR,GX_LINEAR);
	}
}

static int pipe_highlight(u32 mask, const guVector *center, const guVector *eye, f32 song, f32 fade)
{
	static const u8 slots[7]={0,3,7,5,6,4,2};
	guVector half={0,0,0}, viewdir;
	guVecSub(eye,center,&viewdir);
	guVecNormalize(&viewdir);
	f32 best=0;
	GXColor tint={0,0,0,255};
	for (unsigned i=0; i<7 && i<lite_n; ++i) {
		if (!(mask & (1u<<slots[i]))) continue;
		guVector light={lites[i].x-center->x,lites[i].y-center->y,lites[i].z-center->z};
		f32 distance=sqrtf(guVecDotProduct(&light,&light));
		if (distance<.1f) continue;
		guVecScale(&light,&light,1/distance);
		f32 cosine=-(light.x*lites[i].dx+light.y*lites[i].dy+light.z*lites[i].dz);
		f32 cutoff=cosf(lites[i].cone*M_PI/180.f);
		f32 gain=clampf((cosine-cutoff)/fmaxf(.001f,1-cutoff),0,1);
		u8 r,g,b;
		light_rgb(i,song,&r,&g,&b);
		f32 energy=gain*(r+g+b);
		if (energy<=best) continue;
		best=energy;
		guVecAdd(&light,&viewdir,&half);
		tint=scale_rgb(r,g,b,gain*fade);
	}
	if (best<1 || guVecDotProduct(&half,&half)<.001f) return 0;
	guVecNormalize(&half);
	guVector up={0,1,0},right;
	if (fabsf(half.y)>.98f) up=(guVector){1,0,0};
	guVecCross(&up,&half,&right); guVecNormalize(&right);
	guVecCross(&half,&right,&up);
	Mtx uv={{right.x/.7f,right.y/.7f,right.z/.7f,.5f},
	        {up.x/.7f,up.y/.7f,up.z/.7f,.5f},{0,0,0,1}};
	GX_LoadTexMtxImm(uv,GX_TEXMTX5,GX_MTX2x4);
	GX_SetTexCoordGen(GX_TEXCOORD3,GX_TG_MTX2x4,GX_TG_NRM,GX_TEXMTX5);
	GX_SetNumTexGens(4);
	GX_SetTevKColor(GX_KCOLOR3,tint);
	GX_SetTevKColorSel(GX_TEVSTAGE3,GX_TEV_KCSEL_K3);
	GX_SetTevOrder(GX_TEVSTAGE3,GX_TEXCOORD3,GX_TEXMAP7,GX_COLORNULL);
	GX_SetTevColorIn(GX_TEVSTAGE3,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE3,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
	return 1;
}

static __attribute__((noinline)) void draw_room(Mtx view, const guVector *eye, f32 song, f32 fade)
{
	u32 i;
	s32 last_slot = -1;
	u8 scale = cv_gl_overbright >= 1.0f ? GX_CS_SCALE_2 : GX_CS_SCALE_1;

	if (!room_nparts && !surf_nparts)
		return;
	GX_LoadPosMtxImm(view, GX_PNMTX0);
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_INDEX16);
	GX_SetVtxDesc(GX_VA_NRM, GX_INDEX16);
	GX_SetVtxDesc(GX_VA_TEX0, GX_INDEX16);
	GX_SetNumTexGens(1);
	GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
	GX_SetNumTevStages(1);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_1);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_NRM, GX_NRM_XYZ, GX_S8, 6);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
	GX_SetVtxDesc(GX_VA_CLR0, GX_INDEX8);
	GX_SetArray(GX_VA_CLR0, (void *)room_palette, 4);
	/* The room has no specular stage. Its eighth slot can carry the blue fill. */
	static GXLightObj room_fill ATTRIBUTE_ALIGN(32);
	put_point(&room_fill, 8, song, view, -310, 43, 3, 136 * ROOM_PCT / 100 > 255 ? 255 : 136 * ROOM_PCT / 100, 109 * ROOM_PCT / 100 > 255 ? 255 : 109 * ROOM_PCT / 100, 255 * ROOM_PCT / 100 > 255 ? 255 : 255 * ROOM_PCT / 100, fade, GX_LIGHT1);
	GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_VTX, GX_SRC_REG,
		GX_LIGHT0 | GX_LIGHT1 | GX_LIGHT2 | GX_LIGHT3 | GX_LIGHT4 | GX_LIGHT5 | GX_LIGHT6 | GX_LIGHT7,
		GX_DF_CLAMP, GX_AF_SPOT);
	GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(235, 230, 245, fade));
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, scale, GX_TRUE, GX_TEVPREV);
	apply_front_pool(song);
	configure_wall_shadows(song, fade);
	/* The drum-rack closeup has a broader reflected spotlight. */
	int broad_highlight = fly && song >= 1662 * fly_dt && song < 2041 * fly_dt;
	GX_LoadTexObj(&pipe_lobe_tex[broad_highlight],GX_TEXMAP7);
	GX_SetNumTexGens(3);
	for (i = 0; i < room_nparts; i++) {
		if ((s32)room_parts[i].slot != last_slot) {
			if (last_slot == 4) GX_SetTexCoordScaleManually(GX_TEXCOORD4, GX_FALSE, 0, 0);
			if (last_slot == 3) {
				apply_front_pool(song);
				GX_SetNumTexGens(3);
			}
			last_slot = (s32)room_parts[i].slot;
			if (last_slot == 4) {
				configure_wall_shadows(song,fade);
				/* Give the gold shadow its own coordinate and texel scale. */
				GX_SetTexCoordGen(GX_TEXCOORD4, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX3);
				GX_SetTexCoordScaleManually(GX_TEXCOORD4, GX_TRUE, 256, 128);
				GX_SetNumTexGens(5);
			}
			if (last_slot == 3) apply_floor_cone(song,fade);
			GX_LoadTexObj(&room_tex[last_slot], GX_TEXMAP0);
			GX_LoadTexObj(&front_pool[last_slot == 4], GX_TEXMAP2);
			/* Steel panels span multiple ATI light regions. GX interpolates
			 * at vertices, so use a continuous, cooler wash across the panel. */
			GXColor tint = last_slot == 4 ? scale_rgb(179, 160, 222, fade)
			                              : scale_rgb(235, 230, 245, fade);
			GX_SetChanMatColor(GX_COLOR0A0, tint);
		}
		GX_SetCullMode(last_slot == 4 ? GX_CULL_FRONT : GX_CULL_NONE);
		GX_SetArray(GX_VA_POS, (void *)room_parts[i].xyz, room_split_arrays ? 6 : 14);
		GX_SetArray(GX_VA_NRM, (void *)room_arrays[i].normals, room_split_arrays ? 3 : 14);
		GX_SetArray(GX_VA_TEX0, (void *)room_arrays[i].uvs, room_split_arrays ? 4 : 14);
		const u8 *batch = room_parts[i].dl, *end = batch + room_parts[i].dl_bytes;
		while (batch < end) {
			const u8 *header = batch;
			u32 mask = rd_u32(&header, end), size = rd_u32(&header, end);
			GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_VTX, GX_SRC_REG,
				last_slot == 4 ? 255u : mask, GX_DF_CLAMP, GX_AF_SPOT);
			unsigned stages = mask & 0x100 ? 11 : 3;
			u32 material = rd_u32(&header,end);
			if (material) {
				guVector center;
				center.x=rd_f32(&header,end);
				center.y=rd_f32(&header,end);
				center.z=rd_f32(&header,end);
				if (pipe_highlight(mask,&center,eye,song,fade)) stages=4;
				/* Restore the warm copper response after the GX spotlight pass. */
				int drum_pipe = broad_highlight && i == 5 && mask == (GX_LIGHT1 | GX_LIGHT5);
				if (material == 1 && last_slot == 0 && ((mask & GX_LIGHT4) || drum_pipe)) {
					u8 stage = GX_TEVSTAGE0 + stages++;
					GX_SetTevOrder(stage, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
					u8 red, green, blue;
					light_rgb(5, song, &red, &green, &blue);
					/* Only lift the shaded copper. Sunlit ridges already reach
					 * the movie exposure without an additional light term. */
					GX_SetTevKColor(GX_KCOLOR2, drum_pipe ? scale_rgb(210, 210, 210, fade)
					                                      : scale_rgb(142, 78, 0, fade));
					GX_SetTevKColorSel(stage, GX_TEV_KCSEL_K2);
					GX_SetTevColorIn(stage, GX_CC_CPREV, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST);
					GX_SetTevColorOp(stage, GX_TEV_SUB, GX_TB_ZERO, drum_pipe ? GX_CS_SCALE_4 : GX_CS_SCALE_1, GX_TRUE, GX_TEVREG0);
					GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
					GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
					stage = GX_TEVSTAGE0 + stages++;
					GX_SetTevOrder(stage, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
					GX_SetTevColor(GX_TEVREG1, drum_pipe ? scale_rgb(35, 37, 11, fade)
					                                      : (GXColor){red / 3, green / 2, 0, 255});
					GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_C0, GX_CC_C1, GX_CC_CPREV);
					GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
					GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
					GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
				}
				/* Warm indirect light on the western rack lifts the shadowed
				 * faces. Reduce the direct term there to retain metal detail. */
				f32 west = clampf((-70.f-center.x)/50.f, 0.f, 1.f);
				if (material == 2) {
					/* ATI doubles base plus specular, then adds one third of the environment. */
					u8 stage = GX_TEVSTAGE0 + stages++;
					reflection_matrix(view);
					GX_SetNumTexGens(5);
					GX_SetTexCoordGen(GX_TEXCOORD4,GX_TG_MTX2x4,GX_TG_NRM,GX_TEXMTX1);
					GX_LoadTexObj(&chrome_tex,GX_TEXMAP1);
					GX_SetTevKColor(GX_KCOLOR0,scale_rgb(42,42,42,fade));
					GX_SetTevKColorSel(stage,GX_TEV_KCSEL_K0);
					GX_SetTevOrder(stage,GX_TEXCOORD4,GX_TEXMAP1,GX_COLORNULL);
					GX_SetTevColorIn(stage,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_CPREV);
					GX_SetTevColorOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_2,GX_TRUE,GX_TEVPREV);
					GX_SetTevAlphaIn(stage,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
					GX_SetTevAlphaOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				} else if (west > 0.f) {
					u8 stage = GX_TEVSTAGE0 + stages++;
					GX_SetTevColor(GX_TEVREG2,scale_rgb(25,19,2,west*fade));
					GX_SetTevKColor(GX_KCOLOR0,(GXColor){255-51*west,255-31*west,255,255});
					GX_SetTevKColorSel(stage,GX_TEV_KCSEL_K0);
					GX_SetTevOrder(stage,GX_TEXCOORDNULL,GX_TEXMAP_NULL,GX_COLORNULL);
					GX_SetTevColorIn(stage,GX_CC_ZERO,GX_CC_CPREV,GX_CC_KONST,GX_CC_C2);
					GX_SetTevColorOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
					GX_SetTevAlphaIn(stage,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
					GX_SetTevAlphaOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				}
			}
			GX_SetNumTevStages(stages);
			GX_CallDispList((void *)(batch+32), size);
			batch += 32 + size;
		}
	}
	if (last_slot == 4) GX_SetTexCoordScaleManually(GX_TEXCOORD4, GX_FALSE, 0, 0);
	GX_SetCullMode(GX_CULL_NONE);
	GX_SetVtxDesc(GX_VA_CLR0, GX_NONE);
	GX_SetNumTexGens(1);
	GX_SetNumTevStages(1);
	GX_LoadLightObj(&instrument_spec, GX_LIGHT1);
	GX_SetVtxAttrFmt(GX_VTXFMT1, GX_VA_NRM, GX_NRM_XYZ, GX_S16, NRM_FRAC);
	GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT0 | GX_LIGHT2 | GX_LIGHT3 | GX_LIGHT4 | GX_LIGHT5 | GX_LIGHT6 | GX_LIGHT7,
		GX_DF_CLAMP, GX_AF_SPOT);
	/* Heads and cymbals use the same light, with their own clamped maps. */
	if (cv_r_lighting_extended >= 1.0f) {
		GX_SetChanAmbColor(GX_COLOR0A0, scale_rgb(57 * AMB_PCT / 100, 53 * AMB_PCT / 100 * AMB_G_PCT / 100, 92 * AMB_PCT / 100, fade));
		GX_SetChanMatColor(GX_COLOR0A0, (GXColor){176, 176, 176, 255});
		GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1,
			GX_TRUE, GX_TEVPREV);
	}
	u8 key_r,key_g,key_b;
	light_rgb(3,song,&key_r,&key_g,&key_b);
	f32 percussion_fill=.46f+.54f*key_g/255.f;
	last_slot = -1;
	/* oBase shades indirect light against the posed head normals. Use the
	 * kit's front overhead fill in the unused diffuse-light slot. */
	static GXLightObj head_fill ATTRIBUTE_ALIGN(32);
	guVector head_lamp={-36,233,241}, head_lamp_view;
	guVecMultiply(view,&head_lamp,&head_lamp_view);
	GX_InitLightPos(&head_fill,head_lamp_view.x,head_lamp_view.y,head_lamp_view.z);
	GX_InitLightColor(&head_fill,scale_rgb(65,69,76,fade));
	GX_InitLightAttn(&head_fill,1,0,0,1,0,0);
	GX_LoadLightObj(&head_fill,GX_LIGHT1);
	u32 next_cymbal = 0;
	for (i = 0; i < surf_nparts; i++) {
		if ((s32)surf_parts[i].slot != last_slot || (i && (surf_parts[i-1].percussion != surf_parts[i].percussion ||
		    surf_parts[i-1].crash != surf_parts[i].crash))) {
			last_slot = (s32)surf_parts[i].slot;
			int head = last_slot == 2 || last_slot == 3;
			GX_SetChanAmbColor(GX_COLOR0A0,head ? scale_rgb(38 * AMB_PCT / 100, 34 * AMB_PCT / 100, 71 * AMB_PCT / 100, fade) : scale_rgb(57 * AMB_PCT / 100, 53 * AMB_PCT / 100 * AMB_G_PCT / 100, 92 * AMB_PCT / 100, fade));
			GX_SetChanCtrl(GX_COLOR0A0,GX_ENABLE,GX_SRC_REG,GX_SRC_REG,
				head ? 255u : (255u ^ GX_LIGHT1),GX_DF_CLAMP,GX_AF_SPOT);
			GX_LoadTexObj(&surf_tex[last_slot], GX_TEXMAP0);
			/* Cymbal, shell, and head textures respond differently to the
			 * percussion lamps. Preserve the head texture in its bright areas. */
			static const GXColor percussion_tint[] = {
				{219,207,207,255}, {210,190,203,255},
				{225,228,213,255}, {225,228,213,255}, {255,247,255,255}
			};
			GXColor tint = percussion_tint[last_slot < 4 ? last_slot : 4];
			GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(tint.r,tint.g,tint.b,surf_parts[i].percussion ? percussion_fill : 1.f));
			if (last_slot == 2 || last_slot == 3) {
				GX_SetTevKColor(GX_KCOLOR2, scale_rgb(16,12,10,fade*(surf_parts[i].percussion ? key_g/255.f : 1.f)));
				GX_SetTevKColorSel(GX_TEVSTAGE1,GX_TEV_KCSEL_K2);
				GX_SetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD0,GX_TEXMAP0,GX_COLORNULL);
				GX_SetTevColorIn(GX_TEVSTAGE1,GX_CC_ZERO,GX_CC_TEXC,GX_CC_KONST,GX_CC_CPREV);
				GX_SetTevColorOp(GX_TEVSTAGE1,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				GX_SetTevAlphaIn(GX_TEVSTAGE1,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
				GX_SetTevAlphaOp(GX_TEVSTAGE1,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
			}
			if (last_slot == 0) {
				GX_LoadTexObj(&cymbal_shading_tex,GX_TEXMAP6);
				GX_SetTevOrder(GX_TEVSTAGE1,GX_TEXCOORD0,GX_TEXMAP6,GX_COLORNULL);
				GX_SetTevColorIn(GX_TEVSTAGE1,GX_CC_ZERO,GX_CC_CPREV,GX_CC_TEXC,GX_CC_ZERO);
				GX_SetTevColorOp(GX_TEVSTAGE1,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				GX_SetTevAlphaIn(GX_TEVSTAGE1,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_TEXA);
				GX_SetTevAlphaOp(GX_TEVSTAGE1,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVREG1);
				/* Brushed brass retains a warm ambient return across the grooves.
				 * Compress the direct response before applying the kit shadows. */
				GXColor brass_fill = scale_rgb(65,48,12,fade);
				if (surf_parts[i].crash == 1) brass_fill = scale_rgb(30,22,4,fade);
				if (surf_parts[i].crash == 2) brass_fill = scale_rgb(97,73,12,fade);
				GX_SetTevColor(GX_TEVREG0,brass_fill);
				GX_SetTevKColor(GX_KCOLOR2,(GXColor){102,102,146,255});
				GX_SetTevKColorSel(GX_TEVSTAGE2,GX_TEV_KCSEL_K2);
				GX_SetTevOrder(GX_TEVSTAGE2,GX_TEXCOORDNULL,GX_TEXMAP_NULL,GX_COLORNULL);
				GX_SetTevColorIn(GX_TEVSTAGE2,GX_CC_C0,GX_CC_CPREV,GX_CC_KONST,GX_CC_ZERO);
				GX_SetTevColorOp(GX_TEVSTAGE2,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				GX_SetTevAlphaIn(GX_TEVSTAGE2,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
				GX_SetTevAlphaOp(GX_TEVSTAGE2,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				/* The cymbal shader weights its water environment by base-map gloss. */
				GX_LoadTexObj(&cymbal_env_tex,GX_TEXMAP7);
				GX_SetTexCoordGen(GX_TEXCOORD1,GX_TG_MTX2x4,GX_TG_NRM,GX_TEXMTX1);
				GX_SetTevOrder(GX_TEVSTAGE3,GX_TEXCOORD1,GX_TEXMAP7,GX_COLORNULL);
				GX_SetTevColorIn(GX_TEVSTAGE3,GX_CC_ZERO,GX_CC_TEXC,GX_CC_A1,GX_CC_ZERO);
				GX_SetTevColorOp(GX_TEVSTAGE3,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVREG0);
				GX_SetTevKColor(GX_KCOLOR3,scale_rgb(30,25,0,fade));
				GX_SetTevKColorSel(GX_TEVSTAGE4,GX_TEV_KCSEL_K3);
				GX_SetTevOrder(GX_TEVSTAGE4,GX_TEXCOORDNULL,GX_TEXMAP_NULL,GX_COLORNULL);
				GX_SetTevColorIn(GX_TEVSTAGE4,GX_CC_ZERO,GX_CC_C0,GX_CC_KONST,GX_CC_CPREV);
				GX_SetTevColorOp(GX_TEVSTAGE4,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				for (u8 stage=GX_TEVSTAGE3;stage<=GX_TEVSTAGE4;++stage) {
					GX_SetTevAlphaIn(stage,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_APREV);
					GX_SetTevAlphaOp(stage,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
				}
			}
			GX_SetNumTexGens(last_slot == 0 ? 2 : 1);
			GX_SetNumTevStages(last_slot == 0 ? 5 : (last_slot == 2 || last_slot == 3 ? 2 : 1));
		}
		struct cymbal_shadow *caster = NULL;
		if (next_cymbal < cymbal_count && cymbal_shadows[next_cymbal].part == i)
			caster = &cymbal_shadows[next_cymbal++];
		load_pose(view, surf_parts[i].pose, song, caster, surf_parts[i].receiver ? surf_parts[i].receiver->local : NULL);
		GX_SetArray(GX_VA_POS, (void *)surf_parts[i].xyz, 16);
		GX_SetArray(GX_VA_NRM, (void *)((const u8 *)surf_parts[i].xyz + 6), 16);
		GX_SetArray(GX_VA_TEX0, (void *)((const u8 *)surf_parts[i].xyz + 12), 16);
		GX_CallDispList((void *)surf_parts[i].dl, surf_parts[i].dl_bytes);
	}
	draw_kit_shadows(view,song,(u8)(key_g*.40f*fade));
	GX_LoadLightObj(&instrument_spec,GX_LIGHT1);
	GX_SetChanAmbColor(GX_COLOR0A0,scale_rgb(57 * AMB_PCT / 100, 53 * AMB_PCT / 100 * AMB_G_PCT / 100, 92 * AMB_PCT / 100, fade));
	GX_SetChanCtrl(GX_COLOR0A0,GX_ENABLE,GX_SRC_REG,GX_SRC_REG,255u ^ GX_LIGHT1,GX_DF_CLAMP,GX_AF_SPOT);
}

/* gl_vsync 0 presents the way the engine does: queue the finished buffer
 * and wait only if the next copy would overwrite a buffer VI is still
 * scanning. gl_vsync 1 waits out the retrace after every present. */
static void present_frame(u32 earliest_field)
{
	void *dst;

	if (cv_gl_vsync >= 1.0f || !xfbs[1]) {
		dst = xfbs[which_fb];
		GX_DrawDone();
		GX_CopyDisp(dst, GX_TRUE);
		GX_Flush();
		if (earliest_field) {
			while ((s32)(earliest_field - gc_retraces) > 0) VIDEO_WaitVSync();
		}
		VIDEO_SetNextFramebuffer(dst);
		VIDEO_Flush();
		VIDEO_WaitVSync();
		if (xfbs[1])
			which_fb ^= 1;
		return;
	}
	if (flip_pending && gc_retraces == flip_retrace) {
		while (gc_retraces == flip_retrace)
			VIDEO_WaitVSync();
	}
	flip_pending = 0;
	dst = xfbs[which_fb];
	GX_CopyDisp(dst, GX_TRUE);
	GX_Flush();
	if (earliest_field) {
		while ((s32)(earliest_field - gc_retraces) > 0) VIDEO_WaitVSync();
	}
	VIDEO_SetNextFramebuffer(dst);
	VIDEO_Flush();
	which_fb ^= 1;
	flip_pending = 1;
	flip_retrace = gc_retraces;
}

static void restore_mesh_tev(void)
{
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_INDEX16);
	GX_SetVtxDesc(GX_VA_NRM, GX_INDEX16);
	GX_SetNumTexGens(0);
	GX_SetNumTevStages(2);
	GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K0);
	GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_KONST, GX_CC_RASC, GX_CC_ZERO);
	GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_1);
	GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR1A1);
	GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ONE, GX_CC_RASC, GX_CC_CPREV);
	GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_KONST);
	GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	GX_SetTevKAlphaSel(GX_TEVSTAGE1, GX_TEV_KASEL_1);
}

static f32 fade_at(f32 t, f32 movie_end)
{
	/* Match the opening exposure ramp after the first black source frame. */
	f32 in = clampf((t - fly_dt) / (2.0f - fly_dt), 0.0f, 1.0f);
	in += in * (1.0f - in) / 3.0f;
	/* ATI holds its last two frames at black. The GX light and material
	 * stages multiply, so compensate their combined falloff near black. */
	f32 black_at = movie_end - 2.0f * fly_dt;
	f32 out = clampf((black_at - t) / 2.0f, 0.0f, 1.0f);
	if (out > 0.0f && out < 1.0f)
		out = sqrtf(out);

	return in < out ? in : out;
}

static void bad_blob(u32 magic, u32 version, u32 ngroups)
{
	SYS_Report("mesh-frame: bad AMSC magic %08x version %u groups %u\n",
		magic, version, ngroups);
	GX_SetCopyClear((GXColor){96, 16, 16, 255}, 0x00FFFFFF);
	while (1) {
		GX_CopyDisp(xfbs[0], GX_TRUE);
		GX_Flush();
		VIDEO_WaitVSync();
	}
}

int main(void)
{
	const u8 *p = marimba_mesh_bin;
	const u8 *end = marimba_mesh_end;
	u32 magic, version, ngroups, g;
	f32 fov;
	Mtx44 proj;
	Mtx view, nrm;
	guVector cam, up, at;
	static struct {
		u32 mat, dl_bytes;
		const u8 *verts, *dl;
	} groups[AMSC_MAX_GROUPS];

	init_video();
	init_gx();

	magic = rd_u32(&p, end);
	version = rd_u32(&p, end);
	ngroups = rd_u32(&p, end);
	p += 6 * sizeof(f32); /* Legacy opening eye and target. */
	fov = rd_f32(&p, end);
	if (magic != AMSC_MAGIC || version != AMSC_VERSION || ngroups == 0 ||
	    ngroups > AMSC_MAX_GROUPS || fov < 5.0f || fov > 120.0f)
		bad_blob(magic, version, ngroups);

	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_INDEX16);
	GX_SetVtxDesc(GX_VA_NRM, GX_INDEX16);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, POS_FRAC);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_S16, NRM_FRAC);

	for (g = 0; g < ngroups; g++) {
		groups[g].mat = rd_u32(&p, end);
		u32 count = rd_u32(&p, end);
		u32 bytes = rd_u32(&p, end);
		p = align32(p);
		if (p > end || !count || count > (size_t)(end - p)/12)
			bad_blob(magic, version, ngroups);
		groups[g].verts = p;
		p = align32(p + count*12);
		if (p > end || !bytes || bytes > (size_t)(end - p))
			bad_blob(magic, version, ngroups);
		groups[g].dl = p;
		groups[g].dl_bytes = bytes;
		if ((groups[g].mat & 255u) == 0)
			prepare_glow_bar(groups[g].mat >> 8, count, groups[g].verts, p, bytes);
		p += bytes;
	}
	DCFlushRange((void *)marimba_mesh_bin, end - marimba_mesh_bin);
	GX_InitTexObj(&chrome_tex, (void *)chrome_bin, 128, 128, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
	GX_LoadTexObj(&chrome_tex, GX_TEXMAP1);
	GX_InitTexObj(&cymbal_shading_tex,(void *)(chrome_bin+128*128*2+64*64),
		128,128,GX_TF_IA8,GX_CLAMP,GX_CLAMP,GX_FALSE);
	GX_InitTexObj(&cymbal_env_tex,(void *)(chrome_bin+128*128*4+64*64),
		128,128,GX_TF_RGB565,GX_CLAMP,GX_CLAMP,GX_FALSE);
	init_bell_highlight();
	init_drum_power();
	init_bar_specular();
	init_pipe_lobe();
	load_fly();
	load_balls();
	load_lights();
	init_floor_cone();
	init_front_pool();
	load_room();
	load_surface();
	init_kit_maps();
	load_shadow();

	{
		/* Sushi2.ini fov is horizontal. guPerspective wants the vertical angle. */
		f32 aspect = (f32)rmode->fbWidth / (f32)rmode->efbHeight;
#ifdef FOV_HFOV
		f32 hfov = (f32)(FOV_HFOV) * (f32)(M_PI / 180.0);
#else
		f32 hfov = fov * (f32)(M_PI / 180.0);
#endif
#ifdef FOV_IS_VERTICAL
		f32 vfov = fov;
#else
		f32 vfov = atanf(tanf(hfov * 0.5f) / aspect) * 2.0f * (f32)(180.0 / M_PI);
#endif

		guPerspective(proj, vfov, aspect, 1.0f, 5000.0f);
		GX_LoadProjectionMtx(proj, GX_PERSPECTIVE);
		SYS_Report("mesh-frame: horizontal fov %.1f vertical %.1f aspect %.3f\n", fov, vfov, aspect);
	}
	SYS_Report("mesh-frame: song %.3f s, ATI movie cuts with Animusic.pth\n", INTRO_SONG_SEC);
	intro_audio_start();
	intro_audio_pump();

	{
		const f32 movie_end = fly ? fly_n * fly_dt : INTRO_SONG_SEC;
		u32 presents = 0;
		u32 origin_retrace = gc_retraces;
		const int pal = VIDEO_GetCurrentTvMode() == VI_PAL;
		const f32 hz = pal ? 50.0f : 60000.0f / 1001.0f;
		const f32 cut_lead = pal ? .03f : .05005f;
		SYS_Report("mesh-frame: video mode %s\n", pal ? "PAL 50 Hz" : "NTSC 60 Hz");

	while (1) {
#ifndef SONG_ORIGIN
#define SONG_ORIGIN 0.0f
#endif
		u32 song_vbl = gc_retraces - origin_retrace;
		f32 audio_time = intro_audio_time();
		f32 song = (audio_time >= 0 ? audio_time : (f32)song_vbl / hz) + SONG_ORIGIN;
		f32 fade;
#ifdef FREEZE_SONG
		song = (f32)(FREEZE_SONG);
#endif

		if (song >= movie_end) {
			intro_audio_restart();
			intro_audio_pump();
			song_vbl = 0;
			origin_retrace = gc_retraces;
			song = 0.0f;
		}
		if ((song_vbl % 60u) == 0u)
			SYS_Report("mesh-frame: t %.2f presents %u\n", song, presents);
		u32 earliest_field = 0;
		if (fly) {
			/* A heavy outgoing scene can span three NTSC fields. Prepare
			 * the next shot during that interval, with every pose at the cut. */
			f32 frame = song / fly_dt;
			u32 upcoming = (u32)(frame + 1.5f);
			if (upcoming < fly_n) {
				if (!fly_cuts[upcoming] && upcoming > 0) --upcoming;
				if (fly_cuts[upcoming] && upcoming > frame) {
					song = upcoming * fly_dt;
					/* Align scanout with the music in the native recording. */
					earliest_field = origin_retrace + (u32)roundf((song + cut_lead) * hz);
					/* Shot 4 reaches scanout one PAL field early at its authored cut. */
					if (pal && upcoming == 1662u) ++earliest_field;
				}
			}
		}
		fade = fade_at(song, movie_end);
		camera_now(song, &cam, &at, &up);
		guLookAt(view, &cam, &up, &at);
		guMtxInvXpose(view, nrm);
		setup_warm_tev(view, song, fade);
		GX_LoadNrmMtxImm(nrm, GX_PNMTX0);
		GX_SetCopyClear(scale_rgb(46, 16, 42, fade), 0x00FFFFFF);
		GX_SetViewport(0.0f, 0.0f, rmode->fbWidth, rmode->efbHeight, 0.0f, 1.0f);
		draw_room(view, &cam, song, fade);
		restore_mesh_tev();
		for (g = 0; g < ngroups; g++) {
			u32 material = groups[g].mat;
			u32 instances = 1, stride = 0;
			if (material & 0x80u) {
				const u8 *rail = bones_bin + 4, *end = bones_bin + bones_bin_size;
				instances = rd_u32(&rail, end);
				stride = rd_u32(&rail, end);
			}
			GX_SetArray(GX_VA_POS, (void *)groups[g].verts, 12);
			GX_SetArray(GX_VA_NRM, (void *)(groups[g].verts + 6), 12);
			apply_material(material & 0x7fu, fade);
			for (u32 instance = 0; instance < instances; ++instance) {
				Mtx local;
				int brass = (material & 0x7f) == 8;
				load_pose(view, (material >> 8) + instance*stride, song, NULL, brass ? local : NULL);
				if (brass) drum_brass_highlights(local,&cam,song,fade);
				GX_CallDispList((void *)groups[g].dl, groups[g].dl_bytes);
				if (brass) restore_mesh_tev();
			}
		}
		/* Flight positions in the ATI movie trail the music-clock sample by one source tick. */
		f32 ball_time = fmaxf(0, song-1.f/30.f);
		draw_shadows(view, ball_time, fade);
		/* Sample the wall silhouette one third of a shutter interval ahead of the trailing pose. */
		draw_wall_ball_shadows(view, fmaxf(0, song-1.f/45.f), fade);
		draw_balls(view, ball_time, fade);
		draw_bar_glows(view, song, fade);
		present_frame(earliest_field);
		presents++;
		intro_audio_pump();
	}
	}
	return 0;
}
