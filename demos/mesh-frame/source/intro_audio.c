/*
 * Play Audio/AnimusicIntro.mp3, the 204s track Sushi hands to Miles.
 * The installer has no .mid; this mp3 is the performance.
 *
 * libmad decodes on the main thread into a pair of PCM buffers. ASND
 * plays one while the other is filled, then the stream loops.
 */
#include <asndlib.h>
#include <gccore.h>
#include <mad.h>
#include <malloc.h>
#include <string.h>

#include "animusic_intro_bin.h"
#include "intro_audio.h"

/* The nominal 48 kHz mixer clock measured 48042 samples per second
 * against the ATI movie in a full GameCube/Dolphin audio capture. Use the
 * same conversion for ASND pitch and picture time to preserve song tempo. */
#define CUBE_MIXER_HZ 48042u
#define PCM_FRAMES  (1152 * 8)
#define PCM_BYTES   (PCM_FRAMES * 2 * (int)sizeof(s16))

static struct mad_stream stream;
static struct mad_frame frame;
static struct mad_synth synth;
static u8 *src;
static u32 src_size;
static s16 *pcm[2];
static s32 pcm_bytes[2];
static s32 rate;
static int primed;
static int slot;
static int alive;
static u32 start_sample;

static void rewind_decoder(void)
{
	mad_stream_finish(&stream);
	mad_frame_finish(&frame);
	mad_synth_finish(&synth);
	mad_stream_init(&stream);
	mad_frame_init(&frame);
	mad_synth_init(&synth);
	mad_stream_buffer(&stream, src, src_size);
}

static s16 scale_sample(mad_fixed_t sample)
{
	sample += (mad_fixed_t)(1L << (MAD_F_FRACBITS - 16));
	if (sample >= MAD_F_ONE)
		sample = MAD_F_ONE - 1;
	else if (sample < -MAD_F_ONE)
		sample = -MAD_F_ONE;
	return (s16)(sample >> (MAD_F_FRACBITS - 15));
}

static int fill_slot(int n)
{
	s16 *dst = pcm[n];
	u32 filled = 0;

	memset(dst, 0, PCM_BYTES);
	while (filled + 1152u * 4u <= (u32)PCM_BYTES) {
		u32 i, channels, count;

		if (mad_frame_decode(&frame, &stream)) {
			/* End of the track. The picture restarts both together. */
			if (stream.error == MAD_ERROR_BUFLEN)
				break;
			if (MAD_RECOVERABLE(stream.error))
				continue;
			break;
		}
		mad_synth_frame(&synth, &frame);
		channels = synth.pcm.channels;
		count = synth.pcm.length;
		if (channels < 1 || count == 0)
			continue;
		if (rate == 0)
			rate = (s32)synth.pcm.samplerate;
		for (i = 0; i < count; i++) {
			s16 left = scale_sample(synth.pcm.samples[0][i]);
			s16 right = channels > 1 ? scale_sample(synth.pcm.samples[1][i]) : left;

			dst[filled / 2] = left;
			dst[filled / 2 + 1] = right;
			filled += 4;
		}
	}
	if (filled == 0)
		return 0;
	pcm_bytes[n] = (s32)((filled + 31u) & ~31u);
	DCFlushRange(dst, pcm_bytes[n]);
	return 1;
}

void intro_audio_start(void)
{
	/* The blob already ends with MAD_BUFFER_GUARD zero bytes, so libmad can
	 * read it in place. Copying the 5 MB file again blew the 24 MB heap. */
	src = (u8 *)animusic_intro_bin;
	src_size = (u32)animusic_intro_bin_size;
	pcm[0] = memalign(32, PCM_BYTES + 32);
	pcm[1] = memalign(32, PCM_BYTES + 32);
	if (!pcm[0] || !pcm[1] || src_size <= MAD_BUFFER_GUARD) {
		SYS_Report("mesh-frame: intro audio alloc failed\n");
		return;
	}

	mad_stream_init(&stream);
	mad_frame_init(&frame);
	mad_synth_init(&synth);
	mad_stream_buffer(&stream, src, src_size);
	if (!fill_slot(0) || !fill_slot(1) || rate < 8000) {
		SYS_Report("mesh-frame: intro audio decode failed\n");
		return;
	}

	ASND_Init();
	ASND_Pause(0);
	if (ASND_SetVoice(0, VOICE_STEREO_16BIT_BE, (rate * 48000u + CUBE_MIXER_HZ/2) / CUBE_MIXER_HZ, 0, pcm[0], pcm_bytes[0], 255, 255, NULL) != SND_OK) {
		SYS_Report("mesh-frame: intro audio voice rejected\n");
		return;
	}
	alive = 1;
	primed = 0;
	slot = 1;
	start_sample = ASND_GetSampleCounter();
	SYS_Report("mesh-frame: intro audio %u bytes rate %d\n",
		(u32)animusic_intro_bin_size, rate);
}

f32 intro_audio_time(void)
{
	if (!alive)
		return -1.0f;
	/* ASND fixes the output device at 48 kHz. Both picture and music
	 * advance on that clock, including across dropped video retraces. */
	return (f32)(ASND_GetSampleCounter() - start_sample) / CUBE_MIXER_HZ;
}

void intro_audio_restart(void)
{
	if (!alive || !src)
		return;
	rewind_decoder();
	if (!fill_slot(0) || !fill_slot(1)) {
		SYS_Report("mesh-frame: intro audio restart failed\n");
		alive = 0;
		return;
	}
	if (ASND_SetVoice(0, VOICE_STEREO_16BIT_BE, (rate * 48000u + CUBE_MIXER_HZ/2) / CUBE_MIXER_HZ, 0, pcm[0], pcm_bytes[0], 255, 255, NULL) != SND_OK) {
		SYS_Report("mesh-frame: intro audio restart rejected\n");
		alive = 0;
		return;
	}
	primed = 0;
	slot = 1;
	start_sample = ASND_GetSampleCounter();
}

void intro_audio_pump(void)
{
	if (!alive || !ASND_TestVoiceBufferReady(0))
		return;
	if (!primed) {
		if (ASND_AddVoice(0, pcm[1], pcm_bytes[1]) == SND_OK) {
			primed = 1;
		}
		slot = 0;
		return;
	}
	if (!fill_slot(slot))
		return;
	if (ASND_AddVoice(0, pcm[slot], pcm_bytes[slot]) != SND_OK)
		return;
	slot ^= 1;
}
