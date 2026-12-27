# Optional internal idle display power

The compositor normally relies on the desktop's existing power policy. For
standalone DRM sessions without such a policy, opt in with this entry in
`compositor.conf`:

```ini
[Power]
IdleDisplayTimeoutSec=300
```

The default is zero (automatic idle blanking disabled); the accepted range
is 0–86400 seconds. Invalid values also disable automatic blanking. The
login greeter and headless backend never enable automatic blanking. On DRM,
even with the timeout disabled, guarded wake-on-input remains available for
displays powered off by the existing external all-display policy. Wake-only
mode has no idle timer. Existing Wayland idle inhibition and the ScreenSaver
service share the inhibitor count, including the existing lock-screen rules. Sleep and inactive seats
disarm the timer. Real user-activity events follow the compositor's existing
input policy (including its permitted virtual input); moving the pointer by
scene layout is not activity.

The idle policy powers off only active destinations that are currently on,
leaves manually powered-off destinations alone, and uses the existing
lock-before-last-display-off behavior. A failing native power transition
can still leave the session locked; it is not reported as a successful
power-off and the policy does not poll or retry every timer tick.

Input wakes displays automatically powered off by the idle or existing
all-display policy. Explicit per-destination Off/Suspend takes precedence,
even over a display already idle-off, so a closed-lid display is not
unexpectedly woken. A confirmed physically removed or logically disabled
destination loses idle ownership. In contrast, a transient unpublished or
empty recovery layout does not disable a destination. A provisional
nonempty publication is also insufficient until reconciliation has
succeeded. A display preview, its persistence, and any rollback are likewise
provisional until the actual layout is confirmed or restored. Idle ownership
and pending wake survive a tentative disabled destination; confirmation of
the disable prunes it, whereas a successful revert to a previously confirmed
layout restores wake eligibility. Rolling back to a still-unconfirmed
earlier layout does not create confirmation. The timer is disarmed and any wake remains pending across these gaps,
including failed reconciliation or unverified rollback. Both opt-in idle-Off and auto-owned wake-On use the same display
transaction guards as external configuration. If a wake is blocked by an
active preview, topology reconciliation or transaction, it remains pending
until availability and rechecks actual ownership without requiring another
input event. No new external daemon or D-Bus interface is required.
