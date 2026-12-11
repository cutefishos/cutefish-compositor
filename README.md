# Cutefish Compositor

The Cutefish Wayland compositor, with window management, the desktop shell,
the lock screen and Xwayland in one process. Its Wayland server and window
management are designed after Chromium's Exo and Ash.

<img src="screenshots/desktop.jpg" alt="Cutefish desktop" width="1080">

## Dependencies

cutefish-toolkit, the cutefish-framework clients and libwayland 1.23 or newer.
At runtime it needs `adwaita-icon-theme` and `xwayland`. Tests also need
`libgtest-dev`.

## Build

```bash
mkdir build
cd build
cmake -DCMAKE_INSTALL_PREFIX:PATH=/usr ..
make
sudo make install
```

Pass `-DBUILD_TESTING=ON` to build the tests.

## Open-source references

Parts of the compositor were written with an open-source project as their
reference:

- `src/input/pointer_acceleration.cpp`: pointer acceleration curves,
  reimplemented from [IOHIDFamily](https://github.com/apple-oss-distributions/IOHIDFamily)
  (Apple Public Source License 2.0): `IOHIDParametricAcceleration`'s
  parametric curve. Its curve table is the `HIDAccelCurves` table of
  IOHIDFamily's generic HID pointer, converted from 16.16 fixed point, so
  the file is under the APSL 2.0; see [LICENSE.apsl](LICENSE.apsl).

## License

BSD-3-Clause; see [LICENSE](LICENSE). Files that follow Chromium's code keep
its notice in [LICENSE.chromium](LICENSE.chromium), code from sommelier
in [LICENSE.sommelier](LICENSE.sommelier), and
`src/input/pointer_acceleration.cpp` is under the APSL 2.0
([LICENSE.apsl](LICENSE.apsl)).

## Other hardware rendering (hybrid)

The GPU draws the desktop; the CPUs and memory help it where that is cheaper:

- **Cache.** The raster cache (shadows, window outlines, cursors) is now 256
  entries or 48 MiB instead of 16 entries. An overview has more windows than
  16, each with a shadow of its own size, so every frame evicted what the next
  needed and re-drew 16–25 shadow bitmaps (about 20–28 ms of GPU) each time.
- **Occlusion and damage.** Windows hidden under an opaque one, and the parts
  of a window outside the repaint, are not drawn (`CUTEFISH_NO_OCCLUSION=1`
  turns that off).
- **Software fallback.** If the GPU renderer fails to start, the compositor
  leaves a one-shot marker (`$XDG_STATE_HOME/cutefish/software-renderer`) and
  exits; the next start renders on the CPUs with Mesa's llvmpipe (the same
  shaders), and the one after tries the GPU again.

Variables (read at start): `CUTEFISH_RENDERER=hardware|software|auto` (default
auto), `CUTEFISH_HYBRID=off` (no automatic fallback). Hybrid is on in every
power profile; nothing in power-save changes it. The software path needs
Mesa's `kms_swrast` driver installed; it is slow and meant for recovery.

## Shadows and outlines

### Shadows made by the CPU

A window's drop shadow at rest is drawn by a pool thread (`render/cpu_shadow.cpp`,
`render/shadow_worker.cpp`): the frame that first needs it goes without, and the node repaints when the
bitmap is done; the renderer only uploads it. Shadows of windows in motion (Overview, switcher) and
client-drawn silhouettes stay on the GPU. `CUTEFISH_SHADOW=gpu` or `CUTEFISH_HYBRID=off` turns it off.

### Window outline as one image

`paintWindowOutline()` draws a window's outline and highlight from one image the CPU bakes once
(`render/ring_image.cpp`, the same coverage maths as `shaders/rounded_clip.glsl`) as eight pieces in one
draw, instead of two shaded rings: one draw and no program change per window, which is what an
overview with dozens of windows spent its CPU hand-over on. The image is keyed by corner radius (to a
quarter pixel), width, colours and corner style. Widths or sizes it cannot stand in for use the shaded
rings as before. `CUTEFISH_RING=gpu` or `CUTEFISH_HYBRID=off` turns it off.

Shadows of windows in motion in the overview: a ladder size not drawn before is made by the CPU while the
window keeps the shadow it had, stretched; the first size of a window is still drawn by the GPU at once.
### Safe mode

`CUTEFISH_SAFE=1` turns off every optimisation that changes what is drawn or when: occlusion culling,
the baked window outline, shadows made by the CPU, and the adaptive blur resolution. Each also has its own
switch (`CUTEFISH_NO_OCCLUSION`, `CUTEFISH_RING=gpu`, `CUTEFISH_SHADOW=gpu`, `CUTEFISH_NO_ADAPTIVE_BLUR`).
The software fallback (a start after a GPU failure) stays on in safe mode; `CUTEFISH_HYBRID=off` turns it off.
