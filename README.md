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

### One-line install

On a Debian/Ubuntu-based Cutefish system, this fork can be built and
installed with a single command:

```bash
curl -fsSL https://raw.githubusercontent.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes/main/install.sh | bash
```

The script downloads the published prebuilt release when available
(falling back to cloning and building from source, using the system
build dependencies when they are present or a local sysroot otherwise —
nothing is installed system-wide for building) and installs to `/usr`
with sudo, then holds the
`cutefish-compositor` apt package so upgrades do not overwrite the fork
build. Re-running it updates in place. To uninstall later (removing the
apt hold, reinstalling the distro package and deleting the work
directory):

```bash
curl -fsSL https://raw.githubusercontent.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes/main/uninstall.sh | bash
```

## Custom resolutions

Modes the monitor does not advertise can be generated with VESA CVT
reduced blanking and offered beside the EDID modes on every connector:

```bash
cutefish-compositor --custom-mode 1920x1200@60 --custom-mode 2560x1440@144
# or, comma-separated:
CUTEFISH_CUSTOM_MODES="1920x1200@60,2560x1440@144" cutefish-compositor
```

To offer custom modes at every login, export the variable from the session
launcher before it hands over to the session supervisor. With sudo, add this
line to `/usr/bin/cutefish-wayland-session` right before its `exec` line:

```sh
export CUTEFISH_CUSTOM_MODES="1920x1200@60,2560x1440@144"
exec /usr/bin/cutefish-session "$@"
```

Then start a new session for the modes to be offered.

They appear in the display settings and in `displayctl list` like native
modes. Applying one is first tested against the hardware with an atomic
`TEST_ONLY` commit: a timing the GPU or panel rejects fails the operation
and keeps the previous mode, rather than leaving a black screen. A mode
applied this way is saved in `display.json` and restored (and re-tested) at
the next boot, falling back to a native mode if it no longer scans out.
`displayctl custom 1920x1200@60` prints the generated timing as JSON for
hand-written apply files. Custom modes can be offered on hardware that
cannot scan them out; the test commit is what decides.

## Shortcuts and gestures

- **Three- or four-finger swipe** left/right switches desks; swipe up
  opens the overview and swipe down closes it again.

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
