# FIFO pacing on fixed-refresh DRM outputs

A client may discover the standard `wp_fifo_manager_v1` (version 1) and
associate one FIFO object with each surface it wants to pace. This is opt-in;
nothing rate-limits clients that do not request FIFO. The compositor first
announces the global when a published active native route has confirmed a
usable fixed-refresh clock. Creating a logical output, queueing a buffer, or
receiving a timeout is not clock proof. A native timestamp must be no later
than its actual callback receipt, even if feedback or retirement observers
delay validation. Clients already connected may receive
this registry announcement later. A headless server that has never observed a
qualified output does not advertise the extension.

`set_barrier` and `wait_barrier` are wl_surface double-buffered state. A wait
is evaluated against the previous committed barrier; a commit may wait for the
previous barrier and set the next one. A queued paint is not an accepted image.
A selected image can release the wait when the native submission is accepted;
a genuinely clean fixed-refresh slot can release it without rendering or
presenting anything. Neither path fabricates presentation feedback.

Once announced, the global and existing client objects survive temporary loss
of pacing, including DPMS. If a surface no longer has an eligible output, its
wait is cleared for forward progress, not counted as a native latch. Synchronized
subsurfaces ignore the wait. Destroying the manager does not destroy its child
objects; destroying a child leaves already-requested surface state alone. These
are not latency, energy, or delivery guarantees. Clients still need callbacks or
another pacing mechanism when they cannot rely on a non-tearing output.

The protocol XML comes from the installed wayland-protocols package. This
feature does not implement commit timestamps, tearing or variable refresh.

An output admitted to the opt-in experimental VRR private-composition domain
is not a FIFO pacing route during any of its internal timing states, even when
its accepted VRR hint is false. A public fixed route's withdrawal releases
blocked barriers by the ordinary no-pacer rule, not a private image/idle
latch; an already advertised FIFO global and client objects remain usable.
