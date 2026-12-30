# Video Textures

> [!NOTE]
> **[Fork extension](../README.md#fork-extensions)** — `type = Video` requires the fork on D3D11, D3D12 and Vulkan. Ordinary file-backed textures use the existing resource syntax.

Use `type = Video` in a `[Resource]` section to play one video file into a texture. Bind the resource like any other texture.

The video is decoded by Media Foundation, on the GPU where it has a decoder for the codec, on a thread of its own and a D3D11 device of its own on the game's adapter. Only the texture of the resource and a few decoded frames are in video memory, and the game's thread copies one frame a frame into the texture. Video textures work in Direct3D 11, Direct3D 12 and Vulkan games.

## Declaration

### `type = Video`

```ini
[ResourceWallpaper]
type = Video
filename = wallpaper.mp4
```

| Key | Values | Default |
| --- | --- | --- |
| `filename` | the video file, relative to the ini | required |
| `clock` | `time`, `frame_number` | `time` |
| `loop` | `0`, `1` | `1` |
| `speed` | a number greater than 0, at most `100` | `1` |
| `alpha` | `none`, `stacked` | `none` |
| `color_space` | `sRGB`, `Linear` | `sRGB` |
| `pause_unused_frames` | number of frames, at least `1` | `30` |
| `sync` | `0`, `1` | `0` |

`clock`:

* `time`: the most recent video frame whose presentation timestamp is at or before the time since the game started, as reported by the `time` keyword. That frame remains current until the next timestamp.
* `frame_number`: advances one video sample per game frame, starting at the resource's first use. When use resumes, playback advances by the elapsed game frames.

`loop = 0` holds the last frame once the clock passes it. Repeating playback uses the video track's end time with `time` and its decoded sample count with `frame_number`.

`speed` multiplies the playback rate. With `time`, the video position is the time since the game started multiplied by `speed`. With `frame_number`, each game frame advances `speed` video samples, and fractional advances accumulate.

`alpha`:

* `none`: an opaque texture of the size of the video.
* `stacked`: the top half of the video is the colour and the luma of the bottom half is the alpha. The texture is half the height of the video.

`color_space`: `sRGB` makes an `R8G8B8A8_UNORM_SRGB` texture, which shaders sample as linear values, like an sRGB DDS. `Linear` makes an `R8G8B8A8_UNORM` texture.

`pause_unused_frames`: the decoder stops after the resource has not been used for this many frames, and starts again at the frame of the clock when it is used.

`sync`: waits for the frame selected by the playback clock. With `sync = 0`, playback keeps the previous frame while the selected frame is being decoded.

`type = Video` is not supported in [pool](../pools/declaration.md) (`[Pool...]`) sections. The keys of other resource types, such as `format`, `width` or `data`, are ignored.

The first use waits up to three seconds in total for the decoder to open the file and prepare a frame. If the file is still opening, the binding is null until a later use finds the video ready to create its texture. Once the texture exists, it holds zeros until a decoded frame is ready to copy. A failure before the first frame leaves the binding null and allows up to two non-blocking retries on later uses, at least one second after the initial failure and four seconds after the first retry fails. If decoding fails after playback starts, the texture keeps the last frame shown. The log records the failure.

## Binding

The resource is a `Texture2D` with one mip level and can go wherever a texture resource can:

```ini
[TextureOverrideWallpaper]
hash = c712931f
ps-t0 = ResourceWallpaper
```

The frame is brought up to date at the first use of the resource in a frame, by `ps-t0 = ...`, `ResourceCopy = copy ResourceWallpaper` and the like. A use on a deferred context brings it up to date at the next present, so command lists recorded on deferred contexts show the frame of the previous one. Assigning null before first use leaves the video unopened. A resource assigned something else (`ResourceWallpaper = ref ps-t0`) is no longer written to.

## Files

Any file Media Foundation can read and decode works: MP4 or MKV with H.264, HEVC, VP9 or AV1. H.264 is decoded by the GPU on every system with Media Foundation. HEVC needs the HEVC Video Extensions, and AV1 the AV1 Video Extension and a GPU that decodes AV1. Windows N editions need the Media Feature Pack.

`tools\video\encode.ps1` encodes a folder of numbered frames or another video with ffmpeg:

```powershell
.\tools\video\encode.ps1 "C:\Mods\Wallpaper\frames" -Pattern '%03d.dds' -Fps 60 -OutputPath "C:\Mods\Wallpaper\wallpaper.mp4"
```

| Parameter | Description | Default |
| --- | --- | --- |
| `-Pattern` | frame file names, in ffmpeg's printf form | `%03d.dds` |
| `-Fps` | frame rate of a frame sequence | `60` |
| `-Codec` | `h264`, `hevc`, `av1` | `h264` |
| `-Crf` | quality, lower is better and larger | `18` (H.264), `20` (HEVC), `30` (AV1) |
| `-Alpha` | writes the `stacked` layout from the alpha of the frames | off |

The script writes 4:2:0 BT.709 limited range. It forces a keyframe on the first output frame at least half a second after the previous forced keyframe. H.264 and HEVC use at most three reference frames.

## Performance

A 412 frame 1280x720 animation at 60 fps, measured in the D3D12 harness against the same frames as 412 BC1 DDS resources chosen by an `if` chain:

| | 412 DDS resources | `type = Video` (H.264, CRF 18) |
| --- | --- | --- |
| Files | 244 MB | 5.7 MB |
| Video memory of the process | +283 MB | +54 MB |
| Loading on the game's thread | one DDS file a frame during the first loop | none after the first frame |
