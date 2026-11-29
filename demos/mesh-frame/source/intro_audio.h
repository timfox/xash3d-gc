#ifndef INTRO_AUDIO_H
#define INTRO_AUDIO_H

/* AnimusicIntro.mp3, the Miles track the retail demo plays.
 * The movie's soundtrack is this file from t=0. 204.068s is its duration.
 */
#define INTRO_SONG_SEC 204.068f

void intro_audio_start(void);
void intro_audio_pump(void);
/* Seconds since the voice started. The picture uses this, not the frame count. */
f32 intro_audio_time(void);
/* Seek the track back to the start and reset the clock. */
void intro_audio_restart(void);

#endif
