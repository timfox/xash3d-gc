/*
 * Opening marimba shot.
 *
 * Marimba-00..39 plus the four upper arms, in file positions. The camera
 * sits in front of the ring and looks up through both banks, which is the
 * retail movie's opening. fov in the blob is horizontal, matching Sushi2.ini.
 * Bars, brass arms, and rubber joints are separate TEV colors. These meshes
 * have no UVs, so this is still not the .ssh materials.
 *
 * The picture is locked to Audio/AnimusicIntro.mp3, which is the movie's
 * soundtrack from t=0. Fade in and out are the 2s Sushi2.ini fades. The
 * camera holds the aisle, then moves on the movie's shot changes. At 77s
 * the bar bounds lift, and that translation is applied to the whole instrument.
 *
 * Each material is baked once into a GX display list. Positions and normals
 * are s16, and the index order is rearranged for the post-transform cache
 * before that bake. A frame only replays the lists.
 */
#include <gccore.h>
#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "balls_bin.h"
#include "flypath_bin.h"
#include "intro_audio.h"
#include "marimba_mesh_bin.h"
#include "marimba_pose.h"

/* room_blob.S keeps these 32-byte aligned so GX can read them in place. */
extern const u8 room_bin[];
extern const u8 room_bin_end[];
extern const u8 lights_bin[];
extern const u8 lights_bin_end[];
extern const u8 surface_bin[];
extern const u8 surface_bin_end[];

#define AMSC_MAGIC 0x414D5343u
#define AMSC_VERSION 2u
#define AMSC_MAX_GROUPS 8u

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
	void *fifo = memalign(32, 256 * 1024);
	f32 yscale;
	u32 xfb_h;

	memset(fifo, 0, 256 * 1024);
	GX_Init(fifo, 256 * 1024);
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
	f32 x, y, z;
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
	f = song / lite_step;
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
	GX_InitLightAttn(obj, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
	GX_LoadLightObj(obj, (u8)lightid);
}

static void setup_warm_tev(const Mtx view, f32 song, f32 fade)
{
	static GXLightObj key ATTRIBUTE_ALIGN(32);
	static GXLightObj fill ATTRIBUTE_ALIGN(32);
	static GXLightObj warm ATTRIBUTE_ALIGN(32);
	static GXLightObj green ATTRIBUTE_ALIGN(32);
	static GXLightObj spec ATTRIBUTE_ALIGN(32);
	static int chans_ready;
	guVector spec_dir = {1.1f, 140.0f, 231.7f};
	f32 len = sqrtf(spec_dir.x * spec_dir.x + spec_dir.y * spec_dir.y + spec_dir.z * spec_dir.z);
	Mtx rot;

	/* 7 purple over the marimba, 8 blue fill, 2 warm FastRT, 3 green FastRT. */
	put_point(&key, 7, song, view, -114.9f, 186.0f, 311.7f, 158, 105, 219, fade, GX_LIGHT0);
	put_point(&fill, 8, song, view, -310.2f, 43.0f, 3.3f, 135, 110, 255, fade, GX_LIGHT2);
	put_point(&warm, 2, song, view, 53.5f, 96.4f, 298.0f, 255, 240, 156, fade, GX_LIGHT4);
	put_point(&green, 3, song, view, 3.6f, 204.3f, 205.1f, 199, 255, 122, fade, GX_LIGHT5);

	guMtxCopy(view, rot);
	rot[0][3] = rot[1][3] = rot[2][3] = 0.0f;
	spec_dir.x /= len;
	spec_dir.y /= len;
	spec_dir.z /= len;
	guVecMultiply(rot, &spec_dir, &spec_dir);
	GX_InitSpecularDir(&spec, spec_dir.x, spec_dir.y, spec_dir.z);
	GX_InitLightShininess(&spec, 12.0f);
	GX_InitLightColor(&spec, scale_rgb(255, 236, 220, fade));
	GX_LoadLightObj(&spec, GX_LIGHT1);
	GX_SetChanAmbColor(GX_COLOR0A0, scale_rgb(36, 24, 48, fade));

	if (chans_ready)
		return;
	chans_ready = 1;
	GX_SetNumChans(2);
	GX_SetChanCtrl(GX_COLOR0A0, GX_ENABLE, GX_SRC_REG, GX_SRC_REG,
		GX_LIGHT0 | GX_LIGHT2 | GX_LIGHT4 | GX_LIGHT5, GX_DF_CLAMP, GX_AF_NONE);
	GX_SetChanAmbColor(GX_COLOR0A0, scale_rgb(36, 24, 48, fade));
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

/* Flipper reuses a short run of transformed vertices. Sixteen matches the
 * indexed lists this hardware actually hits. */
#define VCACHE 16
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

static int cache_find(const int *cache, u32 v)
{
	int i;

	for (i = 0; i < VCACHE; i++) {
		if (cache[i] == (int)v)
			return i;
	}
	return -1;
}

static void cache_push(int *cache, u32 v)
{
	int i, j;

	for (i = 0; i < VCACHE; i++) {
		if (cache[i] == (int)v)
			break;
	}
	if (i == VCACHE)
		i = VCACHE - 1;
	for (j = i; j > 0; j--)
		cache[j] = cache[j - 1];
	cache[0] = (int)v;
}

/* Average new vertices per triangle. Lower means the cache held more. */
static f32 index_acmr(const u16 *idx, u32 ntri)
{
	int cache[VCACHE];
	u32 t, k, misses;
	int i;

	for (i = 0; i < VCACHE; i++)
		cache[i] = -1;
	misses = 0;
	for (t = 0; t < ntri; t++) {
		for (k = 0; k < 3; k++) {
			u32 v = idx[t * 3 + k];

			if (cache_find(cache, v) < 0)
				misses++;
			cache_push(cache, v);
		}
	}
	return ntri ? (f32)misses / (f32)ntri : 0.0f;
}

/*
 * Walk each vertex fan before leaving it. The display list then reuses
 * vertices that are still in the post-transform cache. One pass over the
 * triangles, so the arm meshes do not stall the first frame.
 */
static void optimize_indices(u16 *idx, u32 icount, u32 vcount)
{
	u32 ntri = icount / 3;
	u32 *ofs, *cursor, *adj, *stack;
	u8 *emitted;
	u16 *out;
	u32 t, v, e, sp, scan, stack_cap;
	int i;

	if (ntri < 2 || vcount == 0)
		return;
	ofs = calloc((size_t)vcount + 1, sizeof(u32));
	emitted = calloc(ntri, 1);
	out = malloc((size_t)icount * sizeof(u16));
	if (!ofs || !emitted || !out) {
		free(ofs);
		free(emitted);
		free(out);
		return;
	}
	for (t = 0; t < ntri; t++) {
		u32 tri[3];

		tri[0] = idx[t * 3];
		tri[1] = idx[t * 3 + 1];
		tri[2] = idx[t * 3 + 2];
		for (i = 0; i < 3; i++) {
			int unique = 1;
			int k;

			if (tri[i] >= vcount) {
				free(ofs);
				free(emitted);
				free(out);
				return;
			}
			for (k = 0; k < i; k++) {
				if (tri[k] == tri[i])
					unique = 0;
			}
			if (unique)
				ofs[tri[i] + 1]++;
		}
	}
	for (v = 1; v <= vcount; v++)
		ofs[v] += ofs[v - 1];
	adj = malloc((size_t)ofs[vcount] * sizeof(u32));
	cursor = malloc((size_t)vcount * sizeof(u32));
	stack_cap = ntri * 6u;
	if (stack_cap < 16)
		stack_cap = 16;
	stack = malloc((size_t)stack_cap * sizeof(u32));
	if (!adj || !cursor || !stack) {
		free(ofs);
		free(emitted);
		free(out);
		free(adj);
		free(cursor);
		free(stack);
		return;
	}
	memcpy(cursor, ofs, (size_t)vcount * sizeof(u32));
	for (t = 0; t < ntri; t++) {
		u32 tri[3];

		tri[0] = idx[t * 3];
		tri[1] = idx[t * 3 + 1];
		tri[2] = idx[t * 3 + 2];
		for (i = 0; i < 3; i++) {
			int unique = 1;
			int k;

			for (k = 0; k < i; k++) {
				if (tri[k] == tri[i])
					unique = 0;
			}
			if (unique)
				adj[cursor[tri[i]]++] = t;
		}
	}

	sp = 0;
	scan = 0;
	e = 0;
	while (e < ntri) {
		u32 tri;
		int found = 0;

		while (sp > 0) {
			tri = stack[--sp];
			if (!emitted[tri]) {
				found = 1;
				break;
			}
		}
		if (!found) {
			while (scan < ntri && emitted[scan])
				scan++;
			if (scan >= ntri)
				break;
			tri = scan++;
		}
		emitted[tri] = 1;
		out[e * 3] = idx[tri * 3];
		out[e * 3 + 1] = idx[tri * 3 + 1];
		out[e * 3 + 2] = idx[tri * 3 + 2];
		e++;
		for (i = 0; i < 3; i++) {
			u32 vert = idx[tri * 3 + i];
			u32 a = ofs[vert];
			u32 b = ofs[vert + 1];
			int seen = 0;
			int k;

			for (k = 0; k < i; k++) {
				if (idx[tri * 3 + k] == vert)
					seen = 1;
			}
			if (seen)
				continue;
			for (v = a; v < b && sp < stack_cap; v++) {
				if (!emitted[adj[v]])
					stack[sp++] = adj[v];
			}
		}
	}
	if (e == ntri)
		memcpy(idx, out, (size_t)icount * sizeof(u16));
	free(ofs);
	free(emitted);
	free(out);
	free(adj);
	free(cursor);
	free(stack);
}

/* 0 bars, 1 brass arms, 2 rubber, 3 drum and pipe metal, 4 strings,
 * 5 tubular bells, 6 cymbals. */
static void apply_material(u32 mat, f32 fade)
{
	u8 kr, kg, kb, br, bg, bb;

	if (mat == 1) {
		kr = 196; kg = 164; kb = 112;
		br = 214; bg = 186; bb = 130;
	} else if (mat == 2) {
		kr = 48; kg = 42; kb = 40;
		br = 70; bg = 62; bb = 58;
	} else if (mat == 3) {
		kr = 168; kg = 164; kb = 176;
		br = 198; bg = 194; bb = 206;
	} else if (mat == 4) {
		/* oStrings_am.ssh vColor (1, 1, 0.6). */
		kr = 230; kg = 220; kb = 120;
		br = 255; bg = 244; bb = 150;
	} else if (mat == 5) {
		kr = 210; kg = 170; kb = 48;
		br = 236; bg = 204; bb = 72;
	} else if (mat == 6) {
		kr = 214; kg = 176; kb = 64;
		br = 240; bg = 210; bb = 96;
	} else {
		/* oMarimbaGlow.ssh diffuse (.30, .25, .08), lifted so the konst
		 * multiply still reads as the brass pipes in the movie. */
		kr = 210; kg = 150; kb = 70;
		br = 230; bg = 170; bb = 80;
	}
	GX_SetTevKColor(GX_KCOLOR0, scale_rgb(kr, kg, kb, fade));
	GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(br, bg, bb, fade));
	GX_SetNumTevStages(mat == 2 ? 1 : 2);
}

/* Animusic.pth, big-endian: magic, count, dt, song-to-path offset, then
 * count * (x,y,z, qx,qy,qz,qw). Song 0 is path time 10 (Sushi2.ini startTime).
 * The movie stays in the aisle until its first cut; the path takes over there
 * so the later cuts land on the same frames as the film. */
#define PATH_MAGIC 0x50415448u
#define BALL_MAGIC 0x42414C4Cu
#define MOVIE_FIRST_CUT 38.37f

static f32 *fly;
static u32 fly_n;
static f32 fly_dt, fly_origin;

static s16 *ball_pos, *ball_nrm;
static void *ball_dl;
static u32 ball_dl_bytes, ball_n, ball_ns;
static f32 ball_c[3], ball_dt, ball_scale;
static const u8 *ball_xyz;

static s16 rd_s16_be(const u8 *s)
{
	return (s16)(((u16)s[0] << 8) | s[1]);
}

static void fly_sample(f32 song, f32 out[7])
{
	f32 t = song + fly_origin;
	f32 f, u, dot, len, bv;
	u32 i, k;
	f32 *a, *b;

	f = fly_dt > 0.0f ? t / fly_dt : 0.0f;
	if (f < 0.0f)
		f = 0.0f;
	if (f > (f32)(fly_n - 2))
		f = (f32)(fly_n - 2);
	i = (u32)f;
	u = f - (f32)i;
	a = fly + i * 7;
	b = a + 7;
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

/* 0 while the movie is still on the opening aisle. 1 once Animusic.pth
 * is driving, which is where its cuts match the film. */
static int camera_now(f32 song, guVector *eye, guVector *at, guVector *upv)
{
	f32 s[7];
	f32 qx, qy, qz, qw, fx, fy, fz, ux, uy, uz, len;

	if (fly_n < 2 || song < MOVIE_FIRST_CUT) {
		/* The bars are a ring centered at (-116, 34, 80). Stage pipes fill
		 * the south approach, so the lens sits east of the ring and looks
		 * west through both banks. */
		*eye = (guVector){-30.0f, 48.0f, 40.0f};
		*at = (guVector){-140.0f, 32.0f, 95.0f};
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
	u32 magic, i;

	magic = rd_u32(&p, end);
	fly_n = rd_u32(&p, end);
	fly_dt = rd_f32(&p, end);
	fly_origin = rd_f32(&p, end);
	if (magic != PATH_MAGIC || fly_n < 2 || fly_dt <= 0.0f)
		return;
	fly = memalign(32, fly_n * 7u * sizeof(f32));
	if (!fly) {
		fly_n = 0;
		return;
	}
	for (i = 0; i < fly_n * 7u; i++)
		fly[i] = rd_f32(&p, end);
	SYS_Report("mesh-frame: fly path %u samples, song 0 = path %.1f\n", fly_n, fly_origin);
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
		ball_pos[i * 3 + 0] = q_pos(rd_f32(&p, end));
		ball_pos[i * 3 + 1] = q_pos(rd_f32(&p, end));
		ball_pos[i * 3 + 2] = q_pos(rd_f32(&p, end));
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
	GX_BeginDispList(dl, dl_cap);
	GX_Begin(GX_TRIANGLES, GX_VTXFMT0, icount);
	for (i = 0; i < icount; i++) {
		u16 ix = rd_u16(&p, end);

		GX_Position1x16(ix);
		GX_Normal1x16(ix);
	}
	GX_End();
	used = GX_EndDispList();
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
	ball_xyz = p;
	SYS_Report("mesh-frame: %u balls, %u samples, display list %u\n", ball_n, ball_ns, used);
	return;
fail:
	ball_n = 0;
	SYS_Report("mesh-frame: ball track rejected\n");
}

static void ball_center(u32 b, f32 song, f32 *x, f32 *y, f32 *z)
{
	f32 f = ball_dt > 0.0f ? song / ball_dt : 0.0f;
	f32 u, ax, ay, az, bx, by, bz;
	u32 i;
	const u8 *s0, *s1;

	if (f < 0.0f)
		f = 0.0f;
	if (f > (f32)(ball_ns - 2))
		f = (f32)(ball_ns - 2);
	i = (u32)f;
	u = f - (f32)i;
	s0 = ball_xyz + ((size_t)b * ball_ns + i) * 6u;
	s1 = s0 + 6;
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

static void draw_balls(const Mtx view, f32 song, f32 fade)
{
	u32 b;

	if (!ball_n || !ball_dl)
		return;
	/* oAnimusicBalls.ssh diffuse is (0.7, 0.7, 0.7). One list, moved per ball. */
	GX_SetTevKColor(GX_KCOLOR0, scale_rgb(180, 180, 190, fade));
	GX_SetChanMatColor(GX_COLOR0A0, scale_rgb(220, 220, 228, fade));
	GX_SetNumTevStages(2);
	GX_SetArray(GX_VA_POS, ball_pos, 6);
	GX_SetArray(GX_VA_NRM, ball_nrm, 6);
	for (b = 0; b < ball_n; b++) {
		Mtx draw;
		f32 x, y, z, ox, oy, oz;

		ball_center(b, song, &x, &y, &z);
		ox = x - ball_c[0];
		oy = y - ball_c[1];
		oz = z - ball_c[2];
		guMtxCopy(view, draw);
		draw[0][3] += draw[0][0] * ox + draw[0][1] * oy + draw[0][2] * oz;
		draw[1][3] += draw[1][0] * ox + draw[1][1] * oy + draw[1][2] * oz;
		draw[2][3] += draw[2][0] * ox + draw[2][1] * oy + draw[2][2] * oz;
		GX_LoadPosMtxImm(draw, GX_PNMTX0);
		GX_CallDispList(ball_dl, ball_dl_bytes);
	}
}

#define ROOM_MAGIC 0x524F4F4Du
#define LITE_MAGIC 0x4C495445u
#define ROOM_MAX_TEX 8
#define ROOM_MAX_PARTS 32

struct mesh_part {
	u32 slot;
	const s16 *xyz;
	const void *dl;
	u32 dl_bytes;
};

static GXTexObj room_tex[ROOM_MAX_TEX] ATTRIBUTE_ALIGN(32);
static u32 room_ntex, room_nparts;
static struct mesh_part room_parts[ROOM_MAX_PARTS];

/* Drum heads, cymbal color, and the pipe map on the instrument shells. */
#define SURF_MAX_TEX 8
#define SURF_MAX_PARTS 16
static GXTexObj surf_tex[SURF_MAX_TEX] ATTRIBUTE_ALIGN(32);
static u32 surf_ntex, surf_nparts;
static struct mesh_part surf_parts[SURF_MAX_PARTS];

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

	magic = rd_u32(&p, end);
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
	if (magic != ROOM_MAGIC || ntex == 0 || ntex > max_tex || pos_frac == 0)
		goto fail;
	for (i = 0; i < ntex; i++) {
		u16 w = rd_u16(&p, end);
		u16 h = rd_u16(&p, end);
		const u8 *texels;

		bytes = rd_u32(&p, end);
		p = align32(p);
		if (w < 8 || h < 8 || bytes < 32 || (size_t)(end - p) < bytes)
			goto fail;
		texels = p;
		p += bytes;
		GX_InitTexObj(&tex[i], (void *)texels, w, h, GX_TF_CMPR, wrap, wrap, GX_FALSE);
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

		p = align32(p);
		if (slot < 0 || (u32)slot >= ntex || vcount == 0 || dl_bytes < 32 ||
		    (size_t)(end - p) < vcount * 16u)
			goto fail;
		parts[i].slot = (u32)slot;
		parts[i].xyz = (const s16 *)p;
		p += vcount * 16u;
		p = align32(p);
		if ((size_t)(end - p) < dl_bytes)
			goto fail;
		parts[i].dl = p;
		parts[i].dl_bytes = dl_bytes;
		p += dl_bytes;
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
}

/* Walls stay in GX CMPR. With extended lighting the texture is multiplied
 * by the hardware N·L (the same four lights as the instruments) and the
 * world's overbright scale. Otherwise the old flat tint is the fallback. */
static void draw_room(Mtx view, f32 song, f32 fade)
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
	if (cv_r_lighting_extended >= 1.0f) {
		/* Reflectance, not a tint. 140 keeps one full spotlight near the
		 * brightness of the retail wall instead of clipping the CMPR texel. */
		GX_SetChanMatColor(GX_COLOR0A0, (GXColor){140, 140, 140, 255});
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
		GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO);
		GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, scale, GX_TRUE, GX_TEVPREV);
	} else {
		u8 pr, pg, pb, wr, wg, wb, gr, gg, gb;
		u32 r, g, b;

		light_rgb(7, song, &pr, &pg, &pb);
		light_rgb(2, song, &wr, &wg, &wb);
		light_rgb(3, song, &gr, &gg, &gb);
		r = (u32)pr / 2u + wr + (u32)gr / 2u;
		g = (u32)pg / 2u + wg + (u32)gg / 2u;
		b = (u32)pb / 2u + wb + (u32)gb / 2u;
		if (r > 255)
			r = 255;
		if (g > 255)
			g = 255;
		if (b > 255)
			b = 255;
		GX_SetTevKColor(GX_KCOLOR1, scale_rgb((u8)r, (u8)g, (u8)b, fade));
		GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
		GX_SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K1);
		GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO);
		GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	}
	for (i = 0; i < room_nparts; i++) {
		if ((s32)room_parts[i].slot != last_slot) {
			last_slot = (s32)room_parts[i].slot;
			GX_LoadTexObj(&room_tex[last_slot], GX_TEXMAP0);
		}
		GX_SetArray(GX_VA_POS, (void *)room_parts[i].xyz, 16);
		GX_SetArray(GX_VA_NRM, (void *)((const u8 *)room_parts[i].xyz + 6), 16);
		GX_SetArray(GX_VA_TEX0, (void *)((const u8 *)room_parts[i].xyz + 12), 16);
		GX_CallDispList((void *)room_parts[i].dl, room_parts[i].dl_bytes);
	}
	/* Heads and cymbals use the same light, with their own clamped maps. */
	last_slot = -1;
	for (i = 0; i < surf_nparts; i++) {
		if ((s32)surf_parts[i].slot != last_slot) {
			last_slot = (s32)surf_parts[i].slot;
			GX_LoadTexObj(&surf_tex[last_slot], GX_TEXMAP0);
		}
		GX_SetArray(GX_VA_POS, (void *)surf_parts[i].xyz, 16);
		GX_SetArray(GX_VA_NRM, (void *)((const u8 *)surf_parts[i].xyz + 6), 16);
		GX_SetArray(GX_VA_TEX0, (void *)((const u8 *)surf_parts[i].xyz + 12), 16);
		GX_CallDispList((void *)surf_parts[i].dl, surf_parts[i].dl_bytes);
	}
}

/* gl_vsync 0 presents the way the engine does: queue the finished buffer
 * and wait only if the next copy would overwrite a buffer VI is still
 * scanning. gl_vsync 1 waits out the retrace after every present. */
static void present_frame(void)
{
	void *dst;

	if (cv_gl_vsync >= 1.0f || !xfbs[1]) {
		dst = xfbs[which_fb];
		GX_DrawDone();
		GX_CopyDisp(dst, GX_TRUE);
		GX_Flush();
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

static f32 clampf(f32 v, f32 lo, f32 hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static f32 fade_at(f32 t)
{
	f32 in = clampf(t / 2.0f, 0.0f, 1.0f);
	f32 out = clampf((INTRO_SONG_SEC - t) / 2.0f, 0.0f, 1.0f);

	return in < out ? in : out;
}

static void pose_at(f32 t, f32 *x, f32 *y, f32 *z)
{
	u32 i;
	f32 u, span;

	if (t <= pose_keys[0].t) {
		*x = pose_keys[0].x;
		*y = pose_keys[0].y;
		*z = pose_keys[0].z;
		return;
	}
	if (t >= pose_keys[pose_key_count - 1].t) {
		*x = pose_keys[pose_key_count - 1].x;
		*y = pose_keys[pose_key_count - 1].y;
		*z = pose_keys[pose_key_count - 1].z;
		return;
	}
	for (i = 0; i + 1 < pose_key_count; i++) {
		if (t < pose_keys[i + 1].t)
			break;
	}
	span = pose_keys[i + 1].t - pose_keys[i].t;
	u = span > 0.0f ? (t - pose_keys[i].t) / span : 0.0f;
	*x = pose_keys[i].x + (pose_keys[i + 1].x - pose_keys[i].x) * u;
	*y = pose_keys[i].y + (pose_keys[i + 1].y - pose_keys[i].y) * u;
	*z = pose_keys[i].z + (pose_keys[i + 1].z - pose_keys[i].z) * u;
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
	const u8 *end = marimba_mesh_bin + marimba_mesh_bin_size;
	u32 magic, version, ngroups, g, i, base, total_v;
	f32 ex, ey, ez, tx, ty, tz, fov;
	Mtx44 proj;
	Mtx view, nrm;
	guVector cam, up, at;
	s16 *pos, *nrm_a;
	struct {
		u32 mat;
		u32 vcount;
		u32 icount;
		u32 base;
		s16 *pos;
		s16 *nrm;
		u16 *idx;
		void *dl;
		u32 dl_bytes;
	} groups[AMSC_MAX_GROUPS];

	init_video();
	init_gx();

	magic = rd_u32(&p, end);
	version = rd_u32(&p, end);
	ngroups = rd_u32(&p, end);
	ex = rd_f32(&p, end);
	ey = rd_f32(&p, end);
	ez = rd_f32(&p, end);
	tx = rd_f32(&p, end);
	ty = rd_f32(&p, end);
	tz = rd_f32(&p, end);
	fov = rd_f32(&p, end);
	if (magic != AMSC_MAGIC || version != AMSC_VERSION || ngroups == 0 ||
	    ngroups > AMSC_MAX_GROUPS || fov < 5.0f || fov > 120.0f)
		bad_blob(magic, version, ngroups);

	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_INDEX16);
	GX_SetVtxDesc(GX_VA_NRM, GX_INDEX16);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, POS_FRAC);
	GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_S16, NRM_FRAC);

	total_v = 0;
	for (g = 0; g < ngroups; g++) {
		u32 mat = rd_u32(&p, end);
		u32 vcount = rd_u32(&p, end);
		u32 icount = rd_u32(&p, end);
		f32 before;

		if (vcount == 0 || icount < 3 || icount % 3 != 0 || vcount > 65535 ||
		    (size_t)(end - p) < (size_t)vcount * 24u + (size_t)icount * 2u)
			bad_blob(magic, version, ngroups);
		groups[g].pos = memalign(32, (vcount * 6u + 31u) & ~31u);
		groups[g].nrm = memalign(32, (vcount * 6u + 31u) & ~31u);
		groups[g].idx = memalign(32, icount * sizeof(u16));
		if (!groups[g].pos || !groups[g].nrm || !groups[g].idx)
			bad_blob(magic, version, ngroups);
		for (i = 0; i < vcount; i++) {
			groups[g].pos[i * 3 + 0] = q_pos(rd_f32(&p, end));
			groups[g].pos[i * 3 + 1] = q_pos(rd_f32(&p, end));
			groups[g].pos[i * 3 + 2] = q_pos(rd_f32(&p, end));
			groups[g].nrm[i * 3 + 0] = q_nrm(rd_f32(&p, end));
			groups[g].nrm[i * 3 + 1] = q_nrm(rd_f32(&p, end));
			groups[g].nrm[i * 3 + 2] = q_nrm(rd_f32(&p, end));
		}
		for (i = 0; i < icount; i++) {
			groups[g].idx[i] = rd_u16(&p, end);
			if (groups[g].idx[i] >= vcount)
				bad_blob(magic, version, ngroups);
		}
		before = index_acmr(groups[g].idx, icount / 3);
		optimize_indices(groups[g].idx, icount, vcount);
		groups[g].mat = mat;
		groups[g].vcount = vcount;
		groups[g].icount = icount;
		groups[g].base = total_v;
		SYS_Report("mesh-frame: group %u mat %u verts %u tris %u acmr %.2f -> %.2f\n",
			g, mat, vcount, icount / 3, before,
			index_acmr(groups[g].idx, icount / 3));
		total_v += vcount;
	}

	for (g = 0; g < ngroups; g++) {
		u32 bytes = (groups[g].vcount * 6u + 31u) & ~31u;

		DCFlushRange(groups[g].pos, bytes);
		DCFlushRange(groups[g].nrm, bytes);
	}
	(void)pos;
	(void)nrm_a;
	(void)base;

	for (g = 0; g < ngroups; g++) {
		u32 dl_cap = groups[g].icount * 8u + 128u;
		u32 used, tight_bytes;
		void *dl, *tight;

		dl = memalign(32, dl_cap);
		if (!dl)
			bad_blob(magic, version, ngroups);
		memset(dl, 0, dl_cap);
		DCInvalidateRange(dl, dl_cap);
		GX_SetArray(GX_VA_POS, groups[g].pos, 6);
		GX_SetArray(GX_VA_NRM, groups[g].nrm, 6);
		GX_BeginDispList(dl, dl_cap);
		/* GX_Begin's count is 16-bit. The drum group is larger than that. */
		for (i = 0; i < groups[g].icount; ) {
			u32 n = groups[g].icount - i;
			u32 k;

			if (n > 65532u)
				n = 65532u;
			GX_Begin(GX_TRIANGLES, GX_VTXFMT0, n);
			for (k = 0; k < n; k++, i++) {
				u16 ix = groups[g].idx[i];

				GX_Position1x16(ix);
				GX_Normal1x16(ix);
			}
			GX_End();
		}
		used = GX_EndDispList();
		if (used == 0)
			bad_blob(magic, version, ngroups);
		tight_bytes = (used + 31u) & ~31u;
		tight = memalign(32, tight_bytes);
		if (!tight)
			bad_blob(magic, version, ngroups);
		memcpy(tight, dl, used);
		DCFlushRange(tight, tight_bytes);
		free(dl);
		free(groups[g].idx);
		groups[g].idx = NULL;
		groups[g].dl = tight;
		groups[g].dl_bytes = used;
		SYS_Report("mesh-frame: group %u display list %u bytes\n", g, used);
	}
	load_fly();
	load_balls();
	load_lights();
	load_room();
	load_surface();

	{
		/* Sushi2.ini fov is horizontal. guPerspective wants the vertical angle. */
		f32 aspect = (f32)rmode->fbWidth / (f32)rmode->efbHeight;
		f32 hfov = fov * (f32)(M_PI / 180.0);
		f32 vfov = atanf(tanf(hfov * 0.5f) / aspect) * 2.0f * (f32)(180.0 / M_PI);

		guPerspective(proj, vfov, aspect, 1.0f, 5000.0f);
		GX_LoadProjectionMtx(proj, GX_PERSPECTIVE);
		SYS_Report("mesh-frame: horizontal fov %.1f vertical %.1f aspect %.3f\n", fov, vfov, aspect);
	}
	(void)ex;
	(void)ey;
	(void)ez;
	(void)tx;
	(void)ty;
	(void)tz;
	SYS_Report("mesh-frame: song %.3f s, aisle then Animusic.pth\n", INTRO_SONG_SEC);
	intro_audio_start();
	intro_audio_pump();

	{
		/* VSync is the retail clock (Sushi.ini vsync = T). A present that
		 * lands one or two retraces late advances the song with the music.
		 * A long stall, such as a frame dump, keeps one song step per
		 * picture so the captured frames stay one tick apart. */
		u32 song_vbl = 0;
		u32 presents = 0;
		u32 last_retrace = gc_retraces;
		const f32 hz = (rmode->viTVMode & VI_PAL) ? 50.0f : 60.0f;
		const u32 catchup = (u32)(cv_fps_max / 20.0f);

	while (1) {
#ifndef SONG_ORIGIN
#define SONG_ORIGIN 0.0f
#endif
		u32 step = 1;
		f32 song, fade, px, py, pz;

		if (cv_gl_vsync < 1.0f) {
			u32 now = gc_retraces;
			u32 d = now - last_retrace;

			last_retrace = now;
			if (d >= 1 && d <= catchup)
				step = d;
		}
		song = (f32)song_vbl / hz + SONG_ORIGIN;
		if (song >= INTRO_SONG_SEC) {
			intro_audio_restart();
			intro_audio_pump();
			song_vbl = 0;
			last_retrace = gc_retraces;
			song = 0.0f;
		}
		if ((song_vbl % 60u) == 0u)
			SYS_Report("mesh-frame: t %.2f presents %u\n", song, presents);
		song_vbl += step;
		fade = fade_at(song);
		camera_now(song, &cam, &at, &up);
		pose_at(song, &px, &py, &pz);
		guLookAt(view, &cam, &up, &at);
		guMtxInvXpose(view, nrm);
		setup_warm_tev(view, song, fade);
		GX_LoadNrmMtxImm(nrm, GX_PNMTX0);
		GX_SetCopyClear(scale_rgb(46, 16, 42, fade), 0x00FFFFFF);
		GX_SetViewport(0.0f, 0.0f, rmode->fbWidth, rmode->efbHeight, 0.0f, 1.0f);
		draw_room(view, song, fade);
		restore_mesh_tev();
		for (g = 0; g < ngroups; g++) {
			Mtx draw;

			guMtxCopy(view, draw);
			/* The bounds lift belongs to the marimba, not the drums or bells. */
			if (groups[g].mat <= 2) {
				draw[0][3] += draw[0][0] * px + draw[0][1] * py + draw[0][2] * pz;
				draw[1][3] += draw[1][0] * px + draw[1][1] * py + draw[1][2] * pz;
				draw[2][3] += draw[2][0] * px + draw[2][1] * py + draw[2][2] * pz;
			}
			GX_LoadPosMtxImm(draw, GX_PNMTX0);
			GX_SetArray(GX_VA_POS, groups[g].pos, 6);
			GX_SetArray(GX_VA_NRM, groups[g].nrm, 6);
			apply_material(groups[g].mat, fade);
			GX_CallDispList(groups[g].dl, groups[g].dl_bytes);
		}
		draw_balls(view, song, fade);
		present_frame();
		presents++;
		intro_audio_pump();
	}
	}
	return 0;
}
