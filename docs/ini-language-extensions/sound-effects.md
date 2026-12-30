# Sound effects

> [!NOTE]
> **[Fork extension](README.md#fork-extensions)** — `[Sound...]` sections and [playback commands](#commands) require a fork build with sound support.

Declare a local MP3 or WAV file in a named `[Sound...]` section. Sound names follow INI namespaces. File paths resolve relative to the declaring INI, with the main INI directory as a fallback.

```ini
[SoundClick]
filename = Sounds\click.wav
volume = 0.7
preload = 1
retrigger = restart

[KeyClick]
key = K
run = CommandListClick

[CommandListClick]
play_sound = SoundClick
```

## Commands

| Command | Effect |
| --- | --- |
| `play_sound = SoundClick` | Request playback once. |
| `play_sound = SoundClick, $gain` | Multiply the sound volume by an expression evaluated at the call site. The multiplier is limited to 0–1. |
| `play_sound = SoundClick, $gain, $speed` | Multiply the resource gain and playback rate by the supplied expressions. |
| `stop_sound = SoundClick` | Cancel pending starts and stop all voices using the configured exit fade. |
| `stop_sound = SoundClick, 150` | Set the exit fade in milliseconds. A shorter duration also shortens a fade already in progress. Use 0 for immediate stop. |
| `trigger_sound = SoundClick, $active` | Request playback when the expression changes from false to true. |

Commands run in the pre phase by default. Use `post` to select the post phase. Each `trigger_sound` remembers the last value it observed at that command location. Skipping a command leaves its previous value unchanged. A shared command list shares this state across its callers.

## Automatic playback

```ini
[Constants]
global $active = 0

[KeyActive]
key = J
type = hold
$active = 1

[SoundEnter]
filename = Sounds\enter.mp3
condition = $active
trigger = rising

[SoundHum]
filename = Sounds\hum.wav
condition = $active
trigger = while_true
loop = 1
```

Automatic conditions run once per game frame after input and the pre phase of `[Present]`, before post commands clear detection variables. They accept global variables, IniParams, constants and deterministic operations on these inputs. Store draw-specific results in global variables. For events that begin and end between evaluations, call `play_sound` directly. A non-finite condition leaves the previous state unchanged. Automatic conditions and explicit commands can each request playback.

| `trigger` | Behavior |
| --- | --- |
| `rising` (default) | Play on false → true. |
| `falling` | Play on true → false. |
| `change` | Play on either transition. |
| `while_true` | Start on entry. Stop this automatic playback on exit, even if the file is still loading. Set `loop = 1` to repeat until exit. |

The first evaluation after startup or F10 sets the starting value. With `play_on_load = 1`, the first evaluation assumes a previous value of false. This also applies to `trigger_sound`. A `while_true` condition starts immediately if initially true. An explicit stop during a true interval suppresses playback until the next entry.

## Sound settings

| Key | Default | Meaning |
| --- | --- | --- |
| `filename` | Required | Relative path to a local .mp3 or .wav file. |
| `volume` | 1 | Gain from 0 to 4 or a resource expression. |
| `rate` | 1 | Playback speed or a resource expression. Speed also changes pitch. |
| `fade_in_ms` | 0 | Time from silence to the current gain at startup. |
| `fade_out_ms` | 0 | Time from current gain to silence on stop or exit from `while_true`. |
| `smooth_ms` | 0 | Time to interpolate a loop's gain and rate from current values to new targets. |
| `preload` | 0 | Prepare samples asynchronously at startup or reload. Otherwise the first request waits for decoding in the background. |
| `loop` | 0 | Repeat the whole file. Embedded loop points are ignored. |
| `condition` | None | Enable automatic playback with the given expression. |
| `play_on_load` | 0 | Treat an initially true value as a rising edge. |
| `once_per_frame` | 1 | Accept one play request per command location per game frame during draws. |
| `retrigger` | ignore | Keep the current voice (`ignore`), replace it (`restart`), or mix voices (`overlap`). Looping sounds cannot use `overlap`. |
| `max_instances` | 4 | For `overlap`, replace the oldest voice of this sound when the limit is reached. |
| `cooldown` | 0 | Minimum interval in milliseconds between accepted requests for this sound, including `while_true` entries. Ignored requests do not extend the interval. |

Multiple keys and separate command locations can request the same sound. A stop resets the per-frame limit but preserves the cooldown. To mix repeated hits from the same draw command, set both `once_per_frame = 0` and `retrigger = overlap`. Replaying a frame for frame generation does not repeat its events.

Disabling mods with `disable_dx12_mods` stops all voices and cancels pending playback. When mods resume, automatic conditions and `trigger_sound` use their first observed values as the starting state. Active `while_true` conditions request playback again. One-shot events from `play_on_load` do not repeat.

## Continuous control

```ini
[Constants]
global $running = 0
global $power = 0

[SoundEngine]
filename = Sounds\engine.wav
preload = 1
loop = 1
condition = $running
trigger = while_true
volume = $power * 0.8
rate = 0.5 + $power * 1.5
fade_in_ms = 100
fade_out_ms = 200
smooth_ms = 40
```

Resource expressions support the same inputs as automatic conditions. Commands evaluate their arguments at the call site. One-shots keep the requested values. Loops track resource expressions during loading and playback. Re-entering `while_true` during a fade continues from the current gain, even if the target gain has changed. A zero resource volume leaves a loop running. An ignored play request leaves its parameters unchanged. Non-finite levels prevent a new start and leave active levels unchanged.

The final voice gain is limited to 0–4 before master volume. Gain above 1 or mixed voices can clip. The final rate is limited to 0.05–8 after multiplication. At rate 2 a clip takes half as long and sounds one octave higher.

Use [`store_async`](commands/README.md#store_async) for a continuously sampled buffer value. Direct playback commands can capture short events between samples.

## Sound resources

```ini
[ResourceMotor]
type = Sound
filename = Sounds\motor.wav
loop = 1
fade_ms = 60

[ResourceHit]
type = Sound
filename = Sounds\hit.wav

[Present]
if $running
    play_sound = ResourceMotor, $power, 0.5 + $power
endif

[CommandListImpact]
play_sound = ResourceHit, 1.2, 0.9
```

These sections preload automatically and do not occupy GPU resource slots. They share decoded samples with `[Sound...]` sections but keep independent playback state. Set `filename`, `loop` and `fade_ms` here. Pass gain (0–4) and rate to `play_sound`. Use `[Sound...]` for automatic conditions, cooldowns and retrigger settings.

Each one-shot call can overlap earlier calls, including calls in the same draw frame. The global voice limit drops excess starts. For a loop, a positive gain starts playback. Each call updates the same voice, including calls with zero gain. After more than 250 ms without a call, the target gain drops to zero. A new call during this fade continues from the current gain. The default `fade_ms = 60` changes gain by one unit in 60 ms. Use 0 for immediate changes. An explicit `stop_sound` cancels the loop immediately unless a duration is supplied.

## Output and limits

The main `d3dx.ini` controls all mod sounds in `[Audio]`. Set `enabled = 0` to disable playback. The defaults are `master_volume = 1` (0–1), `max_voices = 32` (1–256) and `cache_limit_mb = 64` (1–4096 MiB). The engine can drop one-shot requests when queues or voices are full. An active `while_true` loop retries when capacity becomes available. An explicit stop or a false condition cancels that retry.

Requested files take priority over pending preloads. Files already in memory can start before earlier requests that still need decoding. If the output device disconnects, active `while_true` loops and sound resource loops with a current playback request resume after recovery. Resuming the same loop does not restart its cooldown.

Mono and stereo RIFF WAV files with 8-bit or 16-bit PCM or 32-bit IEEE float samples load directly. MP3 and other WAV encodings require Windows Media Foundation and a compatible decoder that produces PCM. Each decoded clip must fit within both the cache budget and 32 MiB. The cache evicts unused clips first. Missing files, unsupported audio and unavailable devices do not prevent graphics commands from running.
