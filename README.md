# Cutefish Compositor

The Cutefish Wayland compositor, with window management, the desktop shell,
the lock screen and Xwayland in one process. Its Wayland server and window
management are designed after Chromium's Exo and Ash.

<img src="screenshots/desktop.jpg" alt="Cutefish desktop" width="1080">

## On-screen keyboard

On a touchscreen, tap the user name or password field to type at login
or after locking. The form moves above the keys. On the desktop, tap a
field that supports Wayland text input. The keyboard button in the menu
bar also works for applications that only accept key events.

[See English and Russian text entry in Firefox](screenshots/on-screen-keyboard.png)

Tap Shift twice to keep it on, swipe down for a key's corner symbol or
drag across the space bar to move the cursor. The down arrow at the
bottom right dismisses the keyboard.

The keyboard uses the active XKB layout. With a non-US layout you can
switch to US for text entry. With a US layout, set `alternateLayout` to
an XKB layout name for a second language. Applications without text-input
support use the seat's current layout.

These settings are optional. Edit the `[Touchscreen]` section of
`~/.config/cutefish/compositor.conf` and sign in again.

```ini
[Touchscreen]
alternateLayout=ru
```

By default the menu button follows touchscreen availability. Set
`onScreenKeyboard=true` to keep it available with a mouse, or
`onScreenKeyboard=false` to disable the feature. The greeter runs under
its own account and follows the selected user's login layout.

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
