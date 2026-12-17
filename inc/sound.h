/*
 * PoqHD sound (src/sound, docs/audio.md): everything the game plays, on one
 * OpenAL Soft device.
 */
#ifndef SOUND_H
#define SOUND_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* with the other patches: the game's sound library (Mfx.dll) and its own sound functions taken over, the device opened */
void sound_init(void);

/* headphone 3D sound (g_poqhd.hrtf) changed: heard at once */
void sound_hrtf_apply(void);

/* 16-bit samples written as they are decoded (a video's sound) */
typedef struct SoundStream SoundStream;

SoundStream* sound_stream_open(int rate, int channels);     /* NULL: no sound */
BOOL sound_stream_room(SoundStream* s);                     /* another part can be written */
void sound_stream_write(SoundStream* s, const void* pcm, int bytes);
LONGLONG sound_stream_played(SoundStream* s);               /* the frames heard so far */
BOOL sound_stream_busy(SoundStream* s);                     /* what was written is still being heard */
void sound_stream_close(SoundStream* s);

#ifdef __cplusplus
}
#endif

#endif
