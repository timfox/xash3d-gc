/*
r_gx_snow.h - GameCube-era snow cover (r_gx_snow.c)
*/
#ifndef R_GX_SNOW_H
#define R_GX_SNOW_H

#define SNOW_LIGHT_LMAP		0	/* lightmap page on TEXCOORD1 / TEXMAP2 */
#define SNOW_LIGHT_RAS		1	/* vertex light, COLOR0A0 */
#define SNOW_LIGHT_KONST	2	/* K2 holds the lit snow colour */

void R_GXSnowInit( void );
void R_GXSnowFrame( void );
qboolean R_GXSnowActive( void );
void R_GXSnowfallDraw( void );
void R_GXSnowGlintDraw( void );

#if XASH_GAMECUBE
#include <ogc/gu.h>
void R_GXSnowLoadMtx( Mtx model );
void R_GXSnowBindTextures( void );
void R_GXSnowSetNormalCover( Mtx model );
void R_GXSnowWorldBegin( void );
int R_GXSnowAppend( int stage, int gens, int light, int light_scale, qboolean ent, qboolean overlay );
qboolean R_GXSnowEntityBegin( cl_entity_t *e, qboolean konst_light );
qboolean R_GXSnowBoxBegin( const float *mins, const float *maxs, const byte *light_rgb );
qboolean R_GXLightGridSample( const float *org, byte *rgb );
#endif

#endif
