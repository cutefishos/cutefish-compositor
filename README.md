# Cutefish Compositor

The Cutefish Wayland compositor, with window management, the desktop shell,
the lock screen and Xwayland in one process. Its Wayland server and window
management are designed after Chromium's Exo and Ash.

<img src="screenshots/desktop.jpg" alt="Cutefish desktop" width="1080">

## Dependencies

cutefish-toolkit, the cutefish-framework clients and libwayland 1.23 or newer.
The HEIC integration also needs the `cutefish/wallpaper/heic_asset.h` header
installed by cutefish-core. To build against an uninstalled core checkout, set
`-DCUTEFISH_WALLPAPER_INCLUDE_DIR=/path/to/core/cutefish-services/appearance/include`.
It does not add a video player or an image codec to the compositor.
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

## HEIC wallpapers

Settings imports the original file; the shell schedules the resulting local
stills. The selected wallpaper remains the registered cover, and the desktop
and session lock share the ordinary image cache. Registration is not attempted
for arbitrary JPEGs. Light/dark changes and local solar-coordinate edits take
effect without reselecting the wallpaper; clock-based schedules recheck civil
time at least once per minute while awake and immediately after resume. Midnight
wrapping and phase selection are defined in the shared core header. A missing
or unreadable phase falls back to the cover. The login greeter is unchanged.

`heic_wallpaper_test` exercises actual JPEG decoding, the lock and
desktop nodes, time-zone changes on resume, offline location edits, and the
fallback. The three solid-color test images are generated fixtures, not Apple
assets.

## Open-source references

Parts of the compositor were written with an open-source project as their
reference:

- `src/input/pointer_acceleration.cpp`: pointer acceleration curves,
  reimplemented from [IOHIDFamily](https://github.com/apple-oss-distributions/IOHIDFamily)
  (Apple Public Source License 2.0): `IOHIDParametricAcceleration`'s
  parametric curve. Its curve table is the `HIDAccelCurves` table of
  IOHIDFamily's generic HID pointer, converted from 16.16 fixed point, so
  the file is under the APSL 2.0; see [LICENSE.apsl](LICENSE.apsl).
- `src/shell/secrets/keyring_prompter.cpp` and `keyring_exchange.cpp`: the
  `org.gnome.keyring.SystemPrompter` D-Bus interface and its `sx-aes-1`
  secret exchange, written from the interface and message format of
  [gcr](https://gitlab.gnome.org/GNOME/gcr) 3.41.

## License

BSD-3-Clause; see [LICENSE](LICENSE). Files that follow Chromium's code keep
its notice in [LICENSE.chromium](LICENSE.chromium), code from sommelier
in [LICENSE.sommelier](LICENSE.sommelier), and
`src/input/pointer_acceleration.cpp` is under the APSL 2.0
([LICENSE.apsl](LICENSE.apsl)).
