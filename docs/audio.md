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

## 3. What the game does (static analysis: `analysis/audio.md`)

* **Effects.** `snd.lib` ("Mfx sound lib v2"): 2000 boxes (polyphony, a name, up to 5 wave names)
  and 3000 wave headers, then whole RIFF files; 439 boxes used, 494 waves at 11.025 to 44.1 kHz.
  A box plays its voices round-robin, the k-th voice the k-th wave of the box, cycling; a voice
  still playing is restarted with `force`, otherwise the play fails. Volume 0..100 is
  −40..0 dB, under the silence level a sound is not started; pan ±100 is DirectSound's ±10000 mB
  (the far ear only); play mode 1 loops. `Mfx_SND_Adjust` flags: 1 volume, 2 pan;
  `Mfx_SND_Stop(-1)` stops all.
* **Position.** POQ.exe's own wrapper (play `00C0B9C0`, adjust `00C0B830`, about 20 callers)
  makes volume and pan from the source's map position: not played beyond 1400 pixels, full up to
  320, linear in between; pan from |dx| alone. A network game plays everything centred.
* **Long waves.** One streaming slot: the dialogue's voices (`sound\%03d.wav`) and the chapters'
  narration (`sound\C%03d.wav`); `Mfx_LWave_GetPlayTime` times the scene (its unit to be
  confirmed).
* **Music.** `Data\music.txt` (XOR 0x78) maps scenes to tracks; a track plays once and is
  started again after 0 to 11 update ticks; gain = volume / 100 (default 15), halved in mode 0x0A;
  a voice restores the full gain.

Open: play modes other than 1, the long waves' time unit, the scene modes 0x0A / 0x0C / 0x12.

## 4. The design

One OpenAL Soft context on the game's `OpenAL32.dll` (the one its music already uses), HRTF
switched by PoqHD's settings through the context's attributes:

* **Effects.** PoqHD's `Mfx_SND_*` on `snd.lib` read by PoqHD (boxes, voices, round-robin as the
  game has them), waves decoded once and kept, played on sources.
* **Position.** POQ.exe's positional wrapper taken over too: it has the source's map position, so
  a sound gets a direction (left/right from dx, ahead/behind from dy) that HRTF places, and the
  distance rules for the view's width; without HRTF a constant power pan.
* **Long waves.** `Mfx_LWave_*` streamed on a source of their own, the same play time reported.
* **Mfx's players.** Not playing, stopping does nothing; `Mfx_Build`/`Mfx_Release` set up and
  close the engine.
* **Music.** The streaming player on the same context (unchanged behaviour, `music_loop`).
* **The videos' sound.** A streaming source on the same context, its played position the video's
  clock (instead of waveOut).

Removed: DSOAL (`dsound.dll`, `dsoal-aldrv.dll`) and writing `alsoft.ini`, waveOut, the pan
rewriting in `poqhd_fix.c`, Mfx's DirectSound.

## 5. The original's errors corrected

* the pan law: the far ear attenuated by |pan| dB (a sound a third to the side lost 37 dB on one
  ear) → constant power, and with HRTF a direction;
* audible distances tuned for an 800 pixel view → the view's width;
* the music player kept every track in memory (up to ~392 MB) → streamed.

Each correction found while decoding Mfx is added here.

## 6. Stages

1. What is open in section 3 decoded.
2. The engine, the effects and the long waves; development log of every call.
3. Music and the videos' sound on it; DSOAL and waveOut removed.
4. Listened to in play (village, combat, dialogue, videos), HRTF on and off.
