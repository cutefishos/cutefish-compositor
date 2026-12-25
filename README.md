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

## Keyboard layouts

The compositor reads `/etc/default/keyboard` at session startup. For example,
to switch between English (US) and Russian with Alt+Shift, use

```ini
XKBLAYOUT="us,ru"
XKBVARIANT=","
XKBOPTIONS="grp:alt_shift_toggle"
```

With two or more layouts, the menu bar shows the active group. Click the
indicator to select another group. The system list takes precedence over a
saved single layout without replacing it. Variants follow the order of the
layouts, so `XKBVARIANT=",phonetic"` changes only the Russian group.
Changes to the file take effect at the next login.

The Keyboard page in Cutefish Settings applies personal layouts and the
switching shortcut immediately through `org.cutefish.Keyboard1.setLayouts`.
The `Keyboard/layouts` and `Keyboard/layoutSwitch` keys in `compositor.conf`
override the system groups and `grp:` options. Other XKB options are inherited.
Calling `setLayout` with an empty string restores the system defaults.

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
