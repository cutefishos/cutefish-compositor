# Changelog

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
