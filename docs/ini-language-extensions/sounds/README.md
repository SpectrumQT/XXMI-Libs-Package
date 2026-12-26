# Sounds

**XXMI DLL** can play sound from an INI, through [DirectXTK](https://github.com/microsoft/DirectXTK)'s XAudio2 wrapper.

Nothing is created until an INI declares a sound: a mod that makes no sound opens no audio device, mixes nothing and starts no thread.

## Declaring a Sound

A sound is declared in a section whose name begins with `Sound`:

```ini
[SoundClick]
filename = click.wav
volume = 0.8
overlap = true
```

| Key | Default | Meaning |
| --- | --- | --- |
| `filename` | - | The `.wav` to play. Looked up in the folder of the INI that declared it, then in the DLL folder, as `[Resource*]` filenames are. |
| `volume` | `1.0` | A multiplier on the file's own level, from `0` to `16777216`. Values above `1.0` amplify and can clip. |
| `speed` | `1.0` | A multiplier on the file's own rate, from `0.5` to `2.0`. |
| `loop` | `false` | Whether playback repeats until stopped. Ignored with `overlap = true`, with a warning. |
| `overlap` | `false` | Whether each play starts a voice of its own. See [Overlap](#overlap). |

The file must be a real `.wav` holding PCM, IEEE float or MS ADPCM data, and the whole of it is read into RAM. An MP3 or Ogg renamed to `.wav` is the usual mistake and is rejected with a reason on the overlay; convert it first:

```
ffmpeg -i music.mp3 -c:a pcm_s16le music.wav
```

The audio device is first opened, and the files are read, while the INI is read, so `Play` waits for neither. A file that is missing or cannot be loaded shows a notice on the overlay. A missing audio device is only logged, and the DLL looks for one again once a second. If the audio engine itself cannot start, it is tried again only at a config reload. Without a device, `Play` on a sound that owns its voice sets `Status` to `4`. In all these cases the sound is silent and the mod keeps working.

When the audio device is lost, all sounds stop. The DLL opens a device again at once, or looks for one once a second while there is none, and the files stay loaded. A sound does not resume by itself: use `Play` again.

An out-of-range `volume` or `speed` is clamped to its range with a warning. A value that is not a number falls back to the default.

`speed` resamples a single buffer on a single voice, so it shifts the pitch as much as it changes the tempo. XAudio2 creates its voices with a maximum frequency ratio of two, which is where the range comes from.

## Overlap

A `[Sound*]` is played in one of two ways, and `overlap` chooses which:

**`overlap = false`** - the section owns one voice until the next reload of the INI. Each `Play` restarts that voice, cutting off whatever it was already playing, and because the voice is the DLL's own it can be stopped, started part way in, and asked where it is. This is what a music track wants.

**`overlap = true`** - each `Play` takes a voice from the engine, which recycles it once the sound ends. Each play sounds once: `loop` is ignored. Several plays sound at once, so hits in quick succession pile up rather than cutting each other off. Nothing holds those voices afterwards, so such a sound cannot be stopped, cannot be started part way in, and has no single position to report. `Playing` still answers, from the engine's count of the plays of that file still sounding. Setting `Volume` or `Speed` changes only plays that start later. This is what a click or a hit wants.

Each sounding voice costs a resample and a mix on the audio thread, so hundreds of overlapping plays are a CPU cost like any other. There is no count at which a play is refused.

## Playing and Stopping

```ini
[SoundMap]
filename = map.wav

[KeyPlay]
key = p
Run = CommandListPlay

[CommandListPlay]
Play = SoundMap
```

`Play` optionally takes a second argument, an expression giving where in the sound to begin, in milliseconds:

```ini
; Half a second in
Play = SoundMap, 500
Play = SoundMap, $resume_at
```

An offset is only meaningful for a sound that owns its voice; giving one to an overlapping sound is a warning and is ignored. One that is negative or past the end of the sound is logged and plays from the start.

With `loop`, an offset only applies to the first pass. The passes after it repeat the first forward or release loop in the file's `wsmp` chunk, or else the first forward loop in its `smpl` chunk. Audio after the loop region is not played. The whole sound repeats if the file has no such loop, if the loop ends past the audio, or if the offset is at or past the end of the loop.

`Stop` stops a sound that owns its voice, and does nothing to one that overlaps:

```ini
Stop = SoundMap
```

Both commands run once, before the draw call in a section such as `[TextureOverride*]`. Write `post Play` or `post Stop` to run them after it.

Both commands work wherever a command list runs. `[Key]` and `[Preset]` sections do not take them: run a command list that holds them with `Run = CommandList...`. In that list, `post Play` plays the sound when a `type = hold` key is released or a `type = toggle` key goes off.

A reload of the INI stops every sound and resets `Status`.

## Properties

A declared sound answers for its own state through `->`, which makes it a clock to place anything else against:

| Property | Meaning |
| --- | --- |
| `Position` | How far into the sound playback is, in milliseconds, counted from the samples XAudio2 has played rather than from frames. Includes the offset it was started at. |
| `Length` | The length of the file, in milliseconds. |
| `Playing` | `1` while the sound is playing, `0` otherwise. |
| `Status` | The state of the sound, as a number. See the values below. |
| `Speed` | The current speed. It starts as the `speed` of the section and can be set, from `0.5` to `2`. |
| `Volume` | The current volume. It starts as the `volume` of the section and can be set, from `0` to `16777216`. |

```ini
[CommandListBeat]
local $beat = SoundMap->Position / 500
if SoundMap->Playing && SoundMap->Position > SoundMap->Length - 2000
    ; Two seconds left
endif
```

`Position` only answers for a sound that owns its voice, since an overlapping one may have several plays sounding at different points; it reports `0`. `Playing` answers for both, but for an overlapping sound it counts every play of that **file**, so two sections naming one `.wav` answer for each other.

A looping sound's `Position` is not wrapped by its length: it keeps counting up through each pass, so it can exceed `Length`. When the whole sound loops, `SoundMap->Position % SoundMap->Length` is the place within the current pass. When the file has a loop region, passes after the first repeat only that region, and the modulo does not give the place.

The position is in the sound's own time, so `speed` does not change what `Position` and `Length` mean.

The values of `Status` are:

| Value | Meaning |
| --- | --- |
| `0` | Stopped. |
| `2` | Playing. |
| `3` | Finished, after the sound reached its end. |
| `4` | Failed: the file could not be loaded, or the sound could not start. |

A sound that owns its voice reads `4` when its file could not be loaded, also after `Stop`. An overlapping sound reads `2` or `0`, and never `4`.

`Speed` and `Volume` are set in a command list:

```ini
SoundMap->Volume = 0.5
SoundMap->Speed = SoundMap->Speed + 0.1
```

A value outside the range is clamped. A playing sound changes at once, unless it has `overlap = true`. The new value also counts for later plays, until a reload of the INI brings back the values of the section.
