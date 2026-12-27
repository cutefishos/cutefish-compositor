# Power quality

The compositor reads `[Power] Quality` from its `compositor.conf` at startup.
In the default `auto` mode it follows the active power profile. If the profile
is unavailable or unknown, it uses Saver on a battery reported by UPower, or
Full otherwise. The services are optional. To keep a fixed quality, use e.g.:

```ini
[Power]
Quality=full
```

| Quality | Decorative frames | Backdrop |
| --- | --- | --- |
| `full` (performance profile) | Display cadence | Appearance settings |
| `balanced` | Target at most 60 frames/s on average | Appearance settings |
| `saver` (power-saver profile) | Target at most 30 frames/s on average | Solid backdrop instead of capturing what is behind a material |

This is not a display mode switch. The scheduling cap does not slow client
frames, forced frames or an interactive window drag. An explicit
`--frame-rate-cap-hz` overrides just the cadence (zero follows the display).
A material such as the dock may opt out of the normal Reduce Transparency
setting; Saver does not permit that exception. Leaving Saver restores the
appearance setting without rewriting it.

Power transitions do not change the duration of an animation that is in
progress. The existing startup option `--animation-duration-scale` is
unmodified. Shorter decorative motion in Saver would require sampling its
duration per animation, not changing a running animation's time base.
