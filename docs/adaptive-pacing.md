# Experimental adaptive timing policy

`OutputScheduler` retains the fixed vblank-grid policy as its default.
The pure scheduling/lifecycle foundation is used by the explicitly opted
private-composition experiment described below. It is not the default.

- `Fixed`: the original fixed-grid deadline, draw budget, missed-slot
  accounting and configured pending depth.
- `Adaptive`: one outstanding image, no extrapolated vblank grid. A software
  begin is paced by the configured nominal (fastest) mode period and, for
  decorative work, a stricter cap. The kernel controls the real refresh bounds.
- `FixedReanchor`: a confirmed return to fixed timing, waiting for a genuine
  new fixed presentation stamp before restoring fixed-grid accounting.
- `RecoveryRequired`: no new scheduling until the platform confirms that
  fixed timing has been established; outstanding and recovery repaint demand
  is retained.

The variable policy starts only in response to demand. It does not generate
refreshes when idle, extrapolate presentation times, or count a long variable
refresh interval as a missed fixed slot. Callback-only work still has a bounded
software cadence and does not update real presentation timing. Critical demand
bypasses the decorative cap, not pending ownership, nominal pacing or retry
backoff.

## DRM integration contract

1. Opt-in and platform eligibility must be decided outside this class.
   Require verified monotonic real timing, native eligible fullscreen
   scanout, no capture, secure transition, output change or unsupported
   hardware. Start the opted output at pending depth one, drain both actual
   KMS and software queued frames, and check `canChangeTimingHint(frame, …)`
   on the exact currently rendering token before the property request.
2. Test and submit the timing hint atomically with a real image. Call
   `acceptTimingHint` only after successful real acceptance on that token,
   then `submitted`. A rejected hint must not change the scheduler's clock.
   Never call `skipped` for an image which changed a hint. A transition does
   not retroactively change the frame sample already drawn under its old clock.
3. Rearm timers after policy changes. The existing fixed path can round its
   wakeup down within slack. Adaptive/reanchor deadlines are strict: round
   the platform timer *up*, or an early wake could repeatedly rearm at zero.
   Observe `timingMode()` at those boundaries.
4. Record `frameTiming(frame)` on submission, before completion consumes its
   token. The current compositor advertises presentation-time version 1;
   adaptive/transition frames must use refresh interval zero, never a made-up
   fixed refresh estimate. The existing internal target timestamp of a fixed
   frame is not a prediction of adaptive scanout.
5. Pass only a validated actual presentation timestamp to `complete` (real
   monotonic DRM stamp corroborated by the advancing vblank counter;
   accept zero only on an observed wrap, never based on a driver name). Missing, out-of-order, duplicate, future or
   pre-render stamps in a variable epoch do not establish a clock.
   `complete` returning false on an exact pending variable token consumes
   that token and requires recovery, unlike a stale-token failure.
   The backend must abandon that generation's presentation feedback and
   handle buffer lifetime/atomic recovery, not treat a timeout fallback as a
   delivered image.
6. If disabling the adaptive hint, compensating a modeset, losing mastership
   or recovering from invalid timing, do not infer fixed timing from the old
   state. With the hardware confirmed fixed and scheduler tokens drained or
   explicitly retired, call `establishFixedTiming`. The next genuine fixed
   flip is the new anchor; a timing fault disarms the experiment for the
   compositor/seat lifetime, including after reprobe. A suspended
   adaptive display cannot resume without that confirmation. A nominal period
   change while the adaptive epoch is live requires recovery; no stale
   completion may anchor the new epoch.

New deterministic tests exercise irregular cadence, strict callback pacing,
priority, reentrant demand, mode transitions, retry and stale/missing timing.
Existing fixed-mode scheduler tests remain applicable. These pure policy tests do not program DRM properties. The fake-KMS
regression tests also do not establish physical VRR, latency, flicker or
energy results.

## Private-composition experiment

The subsequent experimental integration adds an explicit `--experimental-vrr`
opt-in. It is mutually exclusive with `--prefer-low-refresh-on-startup`;
a requested or admitted private route never uses that startup native-mode
selection trial. Without it the ordinary fixed scheduler, direct scanout and overlay
behavior is unchanged. The experiment is not selected for login, a virtual
or foreign-rendered device, an unsupported driver, a missing KMS capability,
or a topology that was not a single physical native output at discovery.

A selected output has a private-composition domain for its lifetime. Even
when not actively using the adaptive hint or when the hint is rejected, it
does not put client buffers or overlays on hardware planes. This deliberate
tradeoff avoids uncertain client DMA-BUF/explicit-sync release ownership
after a rejected disable, lost event or session change. To restore ordinary
scanout, run without the experimental startup option. Client-direct adaptive
refresh is deferred until safe device-level retention is independently proven.

The private domain never participates in the public fixed-refresh FIFO
pacing bridge, even during its initial Fixed state, an inhibited adaptive
entry, or FixedReanchor. Its actual native receipt and image ownership are
not FIFO selection or latch authority. An ordinary fixed output that lost
its public route withdraws the pacing owner and lets its committed barriers
progress under the existing no-pacer rule; a previously advertised
`wp_fifo_manager_v1` remains bound and advertised. A private-only topology
never introduces the global by itself. A requested but unsupported or
non-admitted output remains an ordinary fixed/FIFO candidate.

An exact native fullscreen primary-plane **scene candidate** is only the
classification signal. Three actual, correlated eligible composed flips of
private primary framebuffers qualify the output; only then can a separately
tested ordinary image commit carry the adaptive hint. A driver can refuse
the hint or accept it without a physical adaptive refresh. A refusal latches
the experiment fixed until actual native mode change/reprobe. Invalid or
lost timing and uncertain native recovery instead trip a compositor/seat
lifetime circuit breaker, shared across newly created output objects and
secondary devices. Restarting without the option always selects the normal
fixed path. Client metadata
alone cannot enable the hint. Capture, protected/lock policy, geometry or
topology ineligibility instead request a critical composed fixed image; a lock
can force verified dark native recovery. The first actual fixed flip is the
new timing anchor.

In the experimental domain an invalid/lost flip does not create a synthetic
presented frame. The pending and previous private framebuffer owners are
retained while recovery attempts an actual blocking CRTC disable, clearing
all assigned native planes (including the cursor), CRTC, connector and
the hint. On a refused disable the live route remains recovery-blocked
and is not proven secure/dark until native reprobe. A lock or explicit
power-Off may darken a route intentionally, without tripping the timing
fault latch when the actual off succeeds; a subsequently committed Off
layout cancels that pending reprobe, even when committed reentrantly by a
retired-feedback callback. The recovery epoch is captured before those
notifications and checked at the actual native invalidation turn. The experiment checks the secure
generation before preparation and every real image commit, including
fixed images. Lost authority after acceptance requires retaining the
accepted owner and recovering to verified darkness rather than labelling
old pixels as secure. Retiring any private native route requires actual
off under the same active seat authority. Seat loss invalidates a cached
dark proof even for an already disabled route; a different master may
have programmed the CRTC during the gap. If teardown cannot verify off,
stop/join the boost worker, disconnect its output callbacks, and revoke/close
the native device before destroying uncertain private framebuffer handles.
Raw modesetting/reprobe cannot re-enter the private selection/render/native
owner-install transaction, including classifier callbacks after ioctl
acceptance. The private domain deliberately has **no native legacy
cursor**. Admission requires an explicitly enumerable assigned cursor
plane and current, unambiguous FB/CRTC attachment on every assigned
plane, with a current CRTC index and complete compatible cursor
inventory. A foreign/omitted attached plane, different CRTC or missing
property forces the ordinary fixed path at admission, or blocks uncertain
retirement for recovery. The unused, never-visible own cursor allocation is retired before
the first private enable. The first accepted blocking native mode clears
every assigned cursor plane atomically with the image; TEST_ONLY and old
master metadata do not prove clearance. Until current active authority
confirms a fresh zero FB_ID and CRTC_ID on every assigned cursor plane
(and on all assigned planes for Off), the startup cursor remains Held and the private route
does not offer a second scene cursor. It uses the ordinary scene-rendered
cursor thereafter, without any private legacy image/move/hide/tint or
deferred upload. Seat loss revokes this clear proof, and recovery checks
current assigned-plane attachment rather than detaching a foreign CRTC.
An accepted blocking off can release a replaced private framebuffer without
proving the route dark: contradictory readback blocks reopening and does
not certify lock, cursor visibility or fixed timing. With confirmed clear,
the scene cursor stays selected through Off, layout publication and wake;
a successful power commit reevaluates even a stationary cursor. A lost
flip observed inside a rejected configuration recovers after that native
stack unwinds, without waiting for client input or synthesizing feedback.
This can cost more rendering/input work than a hardware cursor and is
another reason this remains an opt-in experiment, not a power result.
Unlike the ordinary retained-FB refresh-only optimization, a private native
mode change uses a freshly prepared owned image even during its fixed epoch.
Provisional display layouts (including an unconfirmed idle/wake layout) veto
adaptive entry and trigger revalidation of an active adaptive route. After
verified dark recovery an explicit accepted disabled layout may supersede
the outstanding reprobe; this does not clear the lifetime timing-fault
latch or implicitly power the panel on. Explicit targeted power-off keeps
precedence over idle wake. Explicit
disable and native modesets discard retiring presentation generations
exactly once; a late event cannot present them. A partially
committed multi-device modeset does not reinstall an earlier experimental
image/hint as compensation; it invokes the existing rollback-failed recovery.
A tested-only mode change has no accepted timing effect.

Diagnostics describe qualification and the **accepted KMS hint**, not a
verified panel refresh interval. Unique extracted real kernel events keep
the same lifetime counters as the ordinary fixed path. Only validated
matching normal private-primary events increment the composited counter;
invalid timing/authority and modeset events are unclassified, and a timeout
increments the timeout counter without synthesizing any completion. No physical VRR operation, energy decrease,
latency reduction or flicker improvement is established by source/fake-KMS
tests. The private composition tradeoff can increase render work versus
direct scanout. Measure on suitable physical hardware before enabling or
recommending this experiment.
