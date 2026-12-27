# AMDGPU clock release before sleep

The compositor's optional AMDGPU peak-clock boost is still disabled when
the session is blocked, inactive, or sleeping. The release ioctl runs on
the existing worker. A failed driver operation is counted as an attempt,
not confirmation that the clock was returned.

On logind's `PrepareForSleep(true)`, the compositor requests clock
release without waiting in the main loop. The existing delay inhibitor
remains open while the visual lock is prepared and the GPU release is
unconfirmed. The two operations run in parallel; a completion on the
worker triggers a fresh readiness query on the main loop. A release
requested by the preceding lock that had already failed can be retried
once for a new sleep request, never in a retry spin.

The existing maximum one-second extra display-preparation delay is now
a one-shot deadline rather than a blocked event loop. At expiry a
warning is logged if release has not been confirmed. Sleep proceeds
only once the session is locked (or there is no lock on the login
screen); the deadline does not bypass this gate. Logind's own delay
inhibitor timeout remains authoritative. Resume cancels the preparation
deadline; notifications from an older worker command cannot release an
inhibitor unless the current readiness and lock conditions allow it.

No new daemon or periodic polling is used. An absent boost or a context
already confirmed at NONE imposes no extra preparation delay.

The worker tests inject success, failure and a stalled ioctl without real
GPU access. Device-specific suspend-to-idle/GFXOFF behavior, actual
hardware clock state and power savings require physical-machine checks.
