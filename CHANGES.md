# Changelog

## fork-2026.12.23d — 2026-12-23

- fix(input): start with Num Lock off and remember its last state (1883b4a)
- fix(shell): move through the launchpad results with Left and Right while searching (#76) (c40fd8a)
- chore: local build 2026-12-23 11:42 (cd02dbe)


## fork-2026.12.23c — 2026-12-23

- fix(desks): show the menu bar as a picture on every desk during the strip (b5389b7)


## fork-2026.12.23b — 2026-12-23

- fix(overview): treat the workspace as empty for the dock in overview (005b27f)
- fix(overview): drive the dock's reveal by the overview progress itself (bf87123)
- fix(overview): drive the dock out and back with the overview progress (0db0010)


## fork-2026.12.23 — 2026-12-23

- perf(overview): stop rendering offscreen desk thumbnails (1f872bc)
- perf(overview): skip the bar diff when nothing changed (129873e)
- fix(overview): keep the next close button under the pointer at the right edge (03fccd7)
- fix(desks): give every desk on the strip its own menu bar copy (b9c0149)
- fix(desks): never show the menu bar when arriving at a fullscreen desk (a0c6b85)
- fix(desks): sync the layout when the strip hands the menu bar back (7bd54ba)
- fix(desks): keep the menu bar glass shadow margins offscreen mid-slide (a3ece3c)
- fix(desks): butt the menu bar copies edge-to-edge, no black gap band (2a0f2c4)
- revert(desks): restore the inter-desk gap for the menu bar (3b5b8d0)
- fix(desks): keep the menu bar glass shadow margins offscreen mid-slide (8dbe3e9)
- revert(desks): undo the menu shadow margin shift and crop (e0508de)


## fork-2026.12.22c — 2026-12-22

- fix(dock): ignore hold gestures with no button down (5b8425d)


## fork-2026.12.22b — 2026-12-22

- fix(dock): debounce magnification leave against hover churn (ba29f23)
- fix(dock): keep magnification focus sticky while over one icon (6f054a9)
- fix(dock): hide the tooltip only when the pointer leaves the dock (e233cbd)


## fork-2026.12.22 — 2026-12-22

- fix(dock): keep magnification stable across the expanded input band (d4447d3)
- fix(overview): keep the dock shown for the whole overview (2e09012)
- fix(overview): ignore fullscreen obstruction for the dock, keep autohide preference (706a641)
- fix(desks): keep the menu bar with the desktop strip (37e0f15)
- fix(desks): keep the menu bar visible and reset it after live switches (97faa2b)
- revert: roll back to fork-2026.12.21e state (ad1e8ca)
- fix(build): adapt shell touch calls to the installed Cutefish toolkit API (29558f5)
- revert(overview): render every desk thumbnail again, no offscreen culling (d45c25f)
- fix(desks): give every desk its own sliding menu bar, mac-style (ac4bd0c)
- fix(desks): slide the real menu bar in, its copy out (a6dbcfb)


## fork-2026.12.21e — 2026-12-21

- fix(desks): leave the dock alone while the pointer rests at the bottom (d637c27)
- test(compositor): restore default OSD and lens-free blur coverage (3a58afa)
- feat(shell): route touchscreen gestures through desktop controls (fd83660)
- feat(shell): drag Dock and Launchpad icons on long press (4c174fa)
- perf(controlcenter): skip repaints when the icon tint is unchanged (48394ae)
- fix(shell): keep panel margins and shadow opacity consistent during transitions (65185bb)
- feat(launchpad): navigate folders by keyboard and move apps between folders (3e957ec)
- fix(wayland): serialize InputMethodLauncher restarts and clean up failed launches (1df5827)
- fix(display): preserve the desktop origin for startup and rotation transitions (4d64ee9)
- fix(display): limit transition repaints to participating displays (c621773)
- feat(wayland): let clients withdraw fullscreen bar hints on the current surface (d78ba8b)
- chore: local build 2026-12-21 17:20 (514c31b)


## fork-2026.12.21e — 2026-12-21

- fix(desks): leave the dock alone while the pointer rests at the bottom (d637c27)
- test(compositor): restore default OSD and lens-free blur coverage (3a58afa)
- feat(shell): route touchscreen gestures through desktop controls (fd83660)
- feat(shell): drag Dock and Launchpad icons on long press (4c174fa)
- perf(controlcenter): skip repaints when the icon tint is unchanged (48394ae)
- fix(shell): keep panel margins and shadow opacity consistent during transitions (65185bb)
- feat(launchpad): navigate folders by keyboard and move apps between folders (3e957ec)
- fix(wayland): serialize InputMethodLauncher restarts and clean up failed launches (1df5827)
- fix(display): preserve the desktop origin for startup and rotation transitions (4d64ee9)
- fix(display): limit transition repaints to participating displays (c621773)
- feat(wayland): let clients withdraw fullscreen bar hints on the current surface (d78ba8b)
- chore: local build 2026-12-21 17:20 (514c31b)


## fork-2026.12.21e — 2026-12-21

- fix(desks): leave the dock alone while the pointer rests at the bottom (d637c27)
- test(compositor): restore default OSD and lens-free blur coverage (3a58afa)
- feat(shell): route touchscreen gestures through desktop controls (fd83660)
- feat(shell): drag Dock and Launchpad icons on long press (4c174fa)
- perf(controlcenter): skip repaints when the icon tint is unchanged (48394ae)
- fix(shell): keep panel margins and shadow opacity consistent during transitions (65185bb)
- feat(launchpad): navigate folders by keyboard and move apps between folders (3e957ec)
- fix(wayland): serialize InputMethodLauncher restarts and clean up failed launches (1df5827)
- fix(display): preserve the desktop origin for startup and rotation transitions (4d64ee9)
- fix(display): limit transition repaints to participating displays (c621773)
- feat(wayland): let clients withdraw fullscreen bar hints on the current surface (d78ba8b)
- chore: local build 2026-12-21 17:20 (514c31b)


## fork-2026.12.21d — 2026-12-21

- fix(overview): anchor the + before creating the desk, not after (e17d22f)


## fork-2026.12.21c — 2026-12-21

- fix(capture): paint shared windows complete regardless of desk state (18e0349)
- fix(capture): keep frame callbacks flowing to captured hidden windows (4e7951c)


## fork-2026.12.21b — 2026-12-21

- fix(clipboard): accept pointer enter serials when copying from a popup (c398a48)
- fix(dock): wait for a usable work area during login display detection (8645efb)


## fork-2026.12.21 — 2026-12-21

- fix(desks): drive the bar rise from the strip position, not the ending desk (8c633f8)
- fix(desks): slide the desktop icons in with their desk (bc8c2f1)
- fix(overview): keep the clicked bar button under the pointer (251c13a)
- fix(overview): recenter the desk bar when the pointer leaves it (2afb05c)
- fix(overview): send the row far right when leaving the + button (00155d3)
- fix(overview): let the bar spill left while the pointer rests on + (0435524)
- fix(overview): center the row on leaving + when it fits, far right when it overflows (fdd1907)
- fix(overview): show the next close button right after a close click (d7ed15e)
- fix(overview): hover the close button actually under the pointer after a removal (112c1d7)
- fix(desks): read fullscreen from the would-be active window, like the layout (76f98dd)


## fork-2026.12.20d — 2026-12-20

- fix(auth): honor the hour cycle without a day period on login and lock screens (3fd64d2)
- fix(wm): keep windows in the work area when a display changes size (25d0362)
- fix(input): hit-test parent surface at its subsurface stack position (d4dce8a)
- feat(shell): adapt Control Center to available network devices (6249532)
- fix(clipboard): keep source writes blocking for history and X11 pastes (723bc6f)


## fork-2026.12.20c — 2026-12-20

- feat(menubar): light the menu title while its shortcut is held (ed912ee)
- fix(menubar): match shifted and other-script shortcut keys and prefetch deep submenus (36b04cf)
- fix(menubar): read the shifted key from the keymap so Zoom In lights its menu (9369d7b)
- test(shell): drive panel and OSD animations on a frame clock the tests advance (ec25def)
- test(wm): compile the window's shaders before timing the client's resize (33df2c0)


## fork-2026.12.20b — 2026-12-20

- fix(desks): slide the dock and menu bar with the live strip (25c6f9d)
- fix(desks): rise the dock and menu bar home during a live switch (48424c8)
- fix(desks): rise the bars with the strip only when leaving fullscreen (ed9424c)
- fix(desks): rise the bars leaving a maximized desk too, without the landing blink (e06f053)
- fix(dock): hold the strip rise until the strip ends (c486fad)
- fix(desks): sink the bars with the strip when arriving at a covering desk (2383613)
- fix(desks): start the rise fully sunk, like the sink ends (21604e0)


## fork-2026.12.20 — 2026-12-20

- fix(overview): skip the wall-hit bounce while the overview is up, stop one already in flight (fc6c666)
- fix(wm): pin a moved window to the work area edges too (1330937)


## fork-2026.12.19e — 2026-12-19

- perf(clipboard): share stored bytes across formats and pending transfers (fc5d5ca)
- perf(render): release obsolete backdrop masks when frames stop (b2b2d48)
- perf(shell): trim freed heap pages after wallpaper, capture and launchpad activity (2d86718)
- perf(wallpaper): keep shared pictures for every active output (a11b9df)
- fix(input): treat QEMU keyboards on arm64 guests as Apple keyboards (5c6b1b3)
- fix(wm): align snapped window content before a late client commit (702ac6c)
- chore: local build 2026-12-19 21:28 (3957922)


## fork-2026.12.19e — 2026-12-19

- No changes since the previous release.


## fork-2026.12.19d — 2026-12-19

- fix(render): never bake transient opacity into captured window textures (92b5571)
- fix(wm): flag shared-edge neighbours as resizing for the whole drag (eefcc8d)
- fix(wm): stretch surfaces to the window size during interactive resizes (13e7e20)
- feat(notification): expand the Clear button on hover and clear in one click (96e44f1)
- fix(xwayland): stretch surfaces to the window size during interactive resizes (e78e68b)
- fix(xwayland): anchor stretched surfaces at the window edge being dragged from (c84a59e)
- revert(wm): undo interactive-resize surface stretching and neighbour resizing flag (a36543b)


## fork-2026.12.19c — 2026-12-19

- fix(capture): derive the portal backend path from this binary's location (b7db334)
- fix(overview): restore faded windows' opacity when the overview ends early (a570f52)


## fork-2026.12.19b — 2026-12-19

- fix(auth): do not start fingerprint verification while preparing for sleep (214020c)
- fix(auth): keep the fingerprint reader running across wake (8942794)
- test(display): compare absolute pointer positions within rounding (86c7654)
- test(render): allow one step of rounding in the blur over children below (3dcc903)


## fork-2026.12.19 — 2026-12-19

- docs(installer): note restarting the portal backend after install for screen recording (b7460cc)
- fix(auth): refresh the lock screen clock on resume (b478719)
- fix(dock): apply the saved edge before showing the dock at login (344bf42)
- fix(switcher): keep applications with modal dialogs in the window cycle (40c7a81)
- fix(wm): bound the wait for a new client frame after snapping (3acc578)
- fix(xwayland): set the themed default cursor on the root window (dc73ee1)
- fix(xwayland): align output positions with the X11 desktop origin (76eb97b)
- fix(input): resend keyboard modifiers after focus returns (cb62f54)
- fix(notifications): pass activation tokens when opening links (bda8d28)
- feat(desks): allow any number of desks (c221b82)
- fix(desks): step desk by desk under held shortcuts, and land with focus on the ending desk's window (042357e)
- feat(desks): unlimited desks, steadier held-key stepping, focus that survives empty desks (d9d72c7)
- fix(release): fall back to system build dependencies when no sysroot is present (a42b4fc)


## fork-2026.12.18c — 2026-12-18

- feat(notification): move the close button to the top-left corner as a glass circle (24280ae)
- feat(overview): move the desk close button to the top-left corner as a glass circle (1099afb)
- fix(overview): hit the desk close button only while it is shown, share its look with the notification one (f01ce67)
- fix(notification): open body links with the desktop's chosen application (3444bcd)


## fork-2026.12.18b — 2026-12-18

- No changes since the previous release.


## fork-2026.12.18 — 2026-12-18

- Simplify custom modes explanation in README (d95efbe)
- fix(wm): end bounds cross-fades whose resized content never arrives (57c8d32)
- fix(input,desks): resend locked modifiers on focus enter, outline the target desk at once, warm incoming desk textures (526d382)


## fork-2026.12.17c — 2026-12-17

- fix(release): pass --repo to gh so push.sh works with multiple remotes (fd21470)
- fix(overview): take the overview away on keyboard and touchpad desk switches (bb9ee93)
- fix(overview): switch desks inside the overview instead of leaving it (a96480d)
- feat(overview): slide desk switches inside the overview, following touchpad fingers (960e353)
- feat(release): record release changes in CHANGES.md from push.sh (e55ffc9)


## fork-2026.12.17b — 2026-12-17

- fix(desks): slide the wallpaper with its desk in live switches, and start live strips on the starting desk (switching to a lower desk no longer jumps)
- feat(i18n): add Hungarian translation (upstream)
- fix(desks): make keyboard desk switches start moving sooner (faster switch spring)
- feat(release): push.sh builds and publishes prebuilt releases in one command

## fork-2026.12.17 — 2026-12-17

- fix(wm): a snapped window no longer freezes when toggled left/right faster than the client commits
- feat(wm): windows pin flush to other windows while moving, and every window chained along a shared edge resizes together, including terminals that round their size to a grid
- feat(desks): continuous and glide desk switches slide the real desk scenes live instead of copied frames

## fork-2026.12.16b — 2026-12-16

- Prebuilt release of main at 7bf868c (upstream switcher bundle fix merged, plus fork features)
