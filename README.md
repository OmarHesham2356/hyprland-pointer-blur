# Hyprland Pointer Blur

Afterimage motion blur for the Hyprland cursor: while the pointer moves, fading
copies of your **real cursor** are drawn along its recent path, so it looks like
camera motion blur rather than a trail.

This is a Hyprland port of the Windows mod
[Pointer Afterimage Motion Blur](https://windhawk.net/mods/pointer-afterimage-motion-blur)
by [sidlikesgrapess](https://github.com/sidlikesgrapess) (Unlicense). The port
keeps the same sampling and alpha math; the rendering happens inside the
compositor instead of in a layered window.

![Effect demo](assets/demo.gif)

*Demo from the original Windows mod, showing the effect this port reproduces.*

![Running on Hyprland](assets/linux-demo.png)

*The port running on Hyprland 0.57.2 (captured from a nested instance).*

## Features

- Uses your real cursor: current theme, shape, size and colours.
- Dense, faint copies along the recent path — reads as a blur, not a trail.
- Optional: hide the real cursor above a speed threshold, leaving only the blur.
- Compositor-level rendering: no overlay window, no IPC polling, no extra lag.
- Fades out and clears itself when the pointer stops; no stuck ghosts.
- Unloads cleanly and restores normal cursor rendering.

## Requirements

- Hyprland **0.57.2** (developed and tested against this version).
- A C++23 compiler.
- Hyprland headers matching the running compositor.

The plugin uses Hyprland's internal APIs, so it must be rebuilt after a
Hyprland upgrade. Other 0.57.x releases will probably work but are untested.

## Install with hyprpm

```sh
hyprpm update
hyprpm add https://github.com/OmarHesham2356/hyprland-pointer-blur
hyprpm enable pointer-blur
hyprpm reload -n
```

`hyprpm update` downloads/installs the headers for your running Hyprland the
first time (it will ask for sudo). If you use a distro package, you can also
install the matching `hyprland-devel` package.

To load enabled plugins automatically at login, add this to your Hyprland
config:

```ini
exec-once = hyprpm reload -n
```

## Build manually

Fedora:

```sh
sudo dnf install hyprland-devel pixman-devel
make
```

Other distros: install the development headers for Hyprland and its
dependencies, then:

```sh
make
```

The output is `pointer-blur.so`.

## Load / unload

```sh
hyprctl plugin load "$PWD/pointer-blur.so"
hyprctl plugin list
hyprctl plugin unload "$PWD/pointer-blur.so"
```

Loading is per session; nothing is written to your config.

## Settings

Settings are environment variables, read when the plugin loads. Unload and
reload to change them:

| Variable | Default | Meaning |
|---|---|---|
| `HYPR_POINTER_BLUR_TRAIL_MS` | `32` | trail window in milliseconds (5–200) |
| `HYPR_POINTER_BLUR_OPACITY` | `0.55` | peak opacity, 0–1 |
| `HYPR_POINTER_BLUR_HIDE_SPEED` | `2400` | hide the real cursor above this speed in logical px/s (`0` = never hide) |
| `HYPR_POINTER_BLUR_SCREENCOPY` | unset | debug: also draw the blur into screenshots/recordings |

Example:

```sh
hyprctl plugin unload "$PWD/pointer-blur.so"
HYPR_POINTER_BLUR_TRAIL_MS=50 \
HYPR_POINTER_BLUR_OPACITY=0.7 \
  hyprctl plugin load "$PWD/pointer-blur.so"
```

## How it works

1. Hooks `CPointerManager::renderSoftwareCursorsFor`.
2. Samples the pointer every rendered frame and keeps the last `TRAIL_MS` of path.
3. Resamples the path roughly every logical pixel.
4. Adds one `CTexPassElement` per copy, using the exact current cursor texture.
5. Per-copy alpha is `life = 1 - age²`, corrected for overlap so dense copies
   accumulate to the target opacity instead of going solid.
6. Copies are added *before* the real cursor element, so the cursor stays crisp
   on top.
7. Above the hide speed, the original cursor draw is skipped.
8. The affected area is damaged each frame, which fades the trail after a stop
   and prevents leftovers.

## Limitations

- Forces software cursor rendering while loaded. This is required to suppress
  the cursor and to guarantee a frame per pointer update; it has a small
  rendering cost and slightly different cursor latency.
- Samples at render rate rather than raw input rate, so very fast tight curves
  can look slightly polygonal.
- No automatic pause for fullscreen games yet.
- Only draws on the monitor under the pointer; monitors hot-added after load
  may keep their hardware cursor.
- Internal-API plugin: a Hyprland update can require small source changes.

## Credits

- Original Windows mod: **sidlikesgrapess** —
  [CursorMotionBlur](https://github.com/sidlikesgrapess/CursorMotionBlur),
  released under the Unlicense.
- Hyprland port: **OmarHesham2356**.

## License

[Unlicense](LICENSE) — public domain, same as the original.
