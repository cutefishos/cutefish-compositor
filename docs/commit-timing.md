# Commit timing v1

The optional staging Wayland protocol `wp_commit_timing_manager_v1` is
advertised only if the compositor has exposed `wp_presentation` with its
MONOTONIC clock and can initialize the deadline wakeup. A headless instance
without that presentation clock does not advertise the protocol. It is not
conditional on a FIFO route or a particular fixed refresh rate.

The timestamp belongs to exactly the next surface commit. A destroyed timer
does not cancel a pending or already committed timestamp. Duplicate timer
objects, duplicate pending timestamps, and invalid nanoseconds are protocol
errors. All unsigned 64-bit seconds are accepted, including values beyond
Linux's signed nanosecond clock range.

## Conservative admission policy

A commit is eligible to enter the existing cache/application path only when
all of its acquire fences, applicable FIFO wait, and actual
`CLOCK_MONOTONIC >= target` constraints permit it. Commit order is retained for
a surface hierarchy, including later untimed updates and synchronization mode
changes. A synchronized child's future content cannot leak into its parent's
earlier visible state.

This is deliberately a conservative first implementation: it never lets a
nominal vblank, predicted animation time, or early render wakeup release
future content. After admission, normal critical surface repaint scheduling
uses the output's existing renderer and scheduler. This can miss the earlier
pre-render opportunity available to a compositor with a proven future
presentation lease; it is not yet optimal nearest-slot prediction. No timing
precision, power, throughput or latency improvement on physical hardware is
claimed.

When a hierarchy's oldest request is blocked solely by time, all such heads
share one absolute one-shot timer. No timer is armed for a head still blocked
by a fence or FIFO. The timer is disarmed when there is no reachable deadline.
A valid timestamp beyond the representable kernel clock remains cancellable
through ordinary resource destruction without overflow, early application or
periodic polling. Queue admission and reparenting enforce the existing-sized
128-request budget on roots with committed timed constraints; pure
fence-only queues keep their previous behavior.

DPMS, seat or route loss, hidden or offscreen placement, and FIFO forward
progress do not clear a timestamp. Expiry while the display is off may update
the compositor's state but cannot manufacture a native flip or presentation
feedback. Hardware submission/presentation continue to be separate events.

A wakeup failure after advertisement withdraws the global and explicitly
fails clients that still own timing constraints, rather than applying their
updates early or silently blocking reachable deadlines.

## Verification scope

The focused tests exercise the official generated request/error ABI over
real libwayland sockets, SHM storage, actual monotonic deadlines, lifetime and
ordered readiness. Native integration tests use Mesa software rendering and
the injected DRM backend to distinguish eligible state, image submission and
presentation. They are not physical panel measurements.
