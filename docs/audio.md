# PoqHD sound: the game's sound library on one engine

The same principle as the drawing (`architecture.md`): PoqHD implements what the game calls to
make sound, on one engine of its own, correcting the original's errors and keeping its design. No
part of the game's sound goes through the original path.

## 1. The boundary (POQ.exe's imports)

* **Mfx.dll**, 18 of its 52 functions:
  * effects: `Mfx_SND_Play`, `Mfx_SND_PlayEx`, `Mfx_SND_Adjust`, `Mfx_SND_Stop`,
    `Mfx_SND_SetVolume`, `Mfx_SND_GetVolume`;
  * long waves: `Mfx_LWave_Play`, `Mfx_LWave_Stop`, `Mfx_LWave_IsPlaying`, `Mfx_LWave_GetPlayTime`;
  * Mfx's own video and audio file players, of which only `Mfx_VIDEO_IsPlaying`,
    `Mfx_VIDEO_Stop`, `Mfx_AF_IsPlaying`, `Mfx_AF_Stop` and `Mfx_HandelPlaybackEvent` are
    imported (their Play is not: nothing is ever playing);
  * `Mfx_Build`, `Mfx_Release`, `__MFX_CONFIG`'s constructor.
* **OpenAL32.dll** (OpenAL Soft 1.25.2), 17 functions, through freealut linked into the exe: the
  music player (one source; Play, Stop, IsPlaying already replaced by PoqHD's streaming player).
* **libvlc.dll**, 13 functions: the videos (replaced: `poqhd_video.c`, `poqhd_mfplay.c`).
* WINMM: timers only. POQ.exe does not import DirectSound; Mfx does.

To be checked statically: no DirectSound, waveOut or MCI reached another way (LoadLibrary,
GetProcAddress) from POQ.exe or the game's other DLLs.

## 2. Today

Three paths, two copies of OpenAL Soft, three devices:

* effects: Mfx → DirectSound → DSOAL (`dsound.dll`, `dsoal-aldrv.dll`: OpenAL Soft), HRTF set by
  writing `alsoft.ini`; PoqHD rewrites the pan values the game passes (`poqhd_fix.c`: a constant
  power pan instead of the far ear's decibels, audible distances for the wider view);
* music: the game's OpenAL Soft, streamed by PoqHD (`poqhd_audio.c`);
* the videos' sound: waveOut (`poqhd_mfplay.c`).

## 3. The design

One OpenAL Soft context on the game's `OpenAL32.dll` (the one its music already uses), HRTF
switched by PoqHD's settings through the context's attributes:

* **Effects.** PoqHD's `Mfx_SND_*`: the game's sound ids → its sound files (`sound\`, 966 WAV;
  Mfx's CSndLib / CSndIdx / CSndBox: to be decoded), decoded once and kept, played on a pool of
  sources. The game's volume and pan become a position (the pan's side as a direction, so HRTF
  places it), with the corrected distance rules.
* **Long waves.** `Mfx_LWave_*` streamed on a source of their own (what the game plays with them:
  to be found).
* **Mfx's players.** Not playing, stopping does nothing; `Mfx_Build`/`Mfx_Release` set up and
  close the engine.
* **Music.** The streaming player on the same context (unchanged behaviour, `music_loop`).
* **The videos' sound.** A streaming source on the same context, its played position the video's
  clock (instead of waveOut).

Removed: DSOAL (`dsound.dll`, `dsoal-aldrv.dll`) and writing `alsoft.ini`, waveOut, the pan
rewriting in `poqhd_fix.c`, Mfx's DirectSound.

## 4. The original's errors corrected

* the pan law: the far ear attenuated by |pan| dB (a sound a third to the side lost 37 dB on one
  ear) → constant power, and with HRTF a direction;
* audible distances tuned for an 800 pixel view → the view's width;
* the music player kept every track in memory (up to ~392 MB) → streamed.

Each correction found while decoding Mfx is added here.

## 5. Stages

1. Mfx decoded statically: the sound library, the ids, what Play, PlayEx and Adjust do with
   volume, pan and their modes, the long waves.
2. The engine, the effects and the long waves; development log of every call.
3. Music and the videos' sound on it; DSOAL and waveOut removed.
4. Listened to in play (village, combat, dialogue, videos), HRTF on and off.
