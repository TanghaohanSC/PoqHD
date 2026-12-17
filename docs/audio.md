# PoqHD sound: the game's sound on one engine

The same principle as the drawing (`architecture.md`): PoqHD implements what the game calls to
make sound, on one engine of its own, correcting the original's errors and keeping its design. No
part of the game's sound goes through the original path. What others have made and maintain is used
where it exists: [OpenAL Soft](https://openal-soft.org/) mixes, places and plays,
[dr_wav](https://github.com/mackron/dr_libs) reads WAV files.

## 1. The boundary (POQ.exe's imports)

* **Mfx.dll**, the game's sound library, 18 of its 52 functions:
  * effects: `Mfx_SND_Play`, `Mfx_SND_PlayEx`, `Mfx_SND_Adjust`, `Mfx_SND_Stop`,
    `Mfx_SND_SetVolume`, `Mfx_SND_GetVolume`;
  * long waves: `Mfx_LWave_Play`, `Mfx_LWave_Stop`, `Mfx_LWave_IsPlaying`, `Mfx_LWave_GetPlayTime`;
  * Mfx's own video and audio file players, of which only `IsPlaying`, `Stop` and
    `Mfx_HandelPlaybackEvent` are imported (not Play: nothing is ever playing);
  * `Mfx_Build`, `Mfx_Release`, and `__MFX_CONFIG`'s constructor, which fills a structure (left
    as it is).
* **OpenAL32.dll**, through freealut linked into the exe: the music player, one object.
* **libvlc.dll**: the videos (`poqhd_video.c`, `poqhd_mfplay.c`).

No other module of the game (EasyRPG, UIWndEx, OmUtil, Gfx3D, BNNet, BugTrap) imports Mfx.

## 2. What the game does

Decoded from POQ.exe (build 8087562) and Mfx.dll.

* **Effects.** `snd.lib` ("Mfx sound lib v2"): 2000 boxes (a number of voices, a name, up to 5
  waves' names) and 3000 wave headers, then whole WAV files; 439 boxes have waves, 494 waves are
  used, 11.025 to 44.1 kHz. A box plays its voices in turn, the k-th the k-th of its waves (over
  again); when the next voice still plays, `force` starts it over, otherwise the play fails. POQ.exe
  forces only the buttons' clicks. Mode 1 loops, any other plays once. A level of 0 to 100 is -40 to
  0 dB.
* **Place.** POQ.exe has a function of its own to play a sound at a point heard from another
  (`0017B9C0`, 22 callers) and one to adjust it (`0017B830`), in pixels of the view, heard from its
  middle: full up to 320, not at all beyond 1400, even in between; the pan from |dx|. The weather
  (and everything in a network game) passes no listener, (0, 0): a distance only. The looping sounds
  of units (`00069D70`) are one per kind, at the level of the nearest one, in the middle.
* **Long waves.** One at a time, at full level whatever the volumes: the dialogues
  (`sound\%03d.wav`) and the chapters' narration (`sound\C%03d.wav`). `Mfx_LWave_GetPlayTime` is in
  whole seconds: the narration's text scrolls by it. A dialogue goes on when its voice has ended.
* **Music.** `Data\music.txt` maps scenes to tracks. A track plays once and is started again after 0
  to 11 updates. The gain is volume / 100 (15 by default); half of it in scenes of type 0x0A (a room
  off the place before it, whose music goes on), none in 0x0C; a voice restores the full gain.

## 3. The engine (`src/sound`)

* **`engine.cpp`**: one device and context on `PoqHD\soft_oal.dll`, OpenAL Soft as its authors
  build it (the game's own `OpenAL32.dll` is left alone and unused). Its thread reads what is played
  from files and follows the system: when the default output is another one, everything goes on
  there. One lock around every use; nothing is held while a file is decoded for a video.
* **`streaming.cpp`**: `Stream`, samples written part by part, and the frame being heard, the
  output's delay included; `Track`, a WAV file kept one second ahead. The music and the voice are
  tracks, a video's sound a stream (`inc/sound.h`) whose position is the video's clock.
* **`effects.cpp`**: `snd.lib`. A wave is read when it is first played and kept; a voice is a source.
* **`mfx.cpp`**: what POQ.exe imports of Mfx.dll.
* **`game.cpp`**: POQ.exe's own functions: the sounds with a place, the units' sounds, the music
  player (its object is only ever passed on to its functions, so freealut and the game's OpenAL are
  never started).

**How a sound is heard.** Every wave is kept as two channels. Without a place it goes to the left
and right outputs as it is, not through the HRTF: the music, the voices, the videos, the buttons,
the weather. With a place its channels are heard together from a direction: the view is a picture in
front of the listener, 1080 original pixels away (over which the original's pan went all the way to
one side), so up on the screen is up. Without HRTF OpenAL Soft pans it between the speakers; a sound
in the middle is as loud either way (measured: 0.596 of it on each speaker, hence `placed_gain`).

**Settings.** `hrtf` in ddraw.ini, 耳机3D音效 in the game's settings, heard at once; `music_loop`.

## 4. The original's errors corrected

* The pan law: the far ear lost |pan| dB (a sound a third to the side 37 dB). Now a direction.
* A sound more than 1080 pixels to the side was not played at all: its pan was out of range.
* The distances were those of an 800 pixel wide view. They are measured in views now.
* The effects' volume was counted three times over (twice by POQ.exe, once by Mfx): at half the
  slider a sound was at -35 dB, not -20. Counted once; and the slider at 0 is silence, not -40 dB.
* A looping sound that went too far stayed at the level it last had. It is not heard.
* Raising the volume from 0 divided by zero.
* The units' looping sounds fell off from the listener on, the others from 320 pixels on. All do.
* The music player loaded whole tracks and kept every one (up to 392 MB), and could not start a
  track while another played.
* A stereo long wave's time was counted twice.
* The primary buffer was set to 22.05 kHz.
