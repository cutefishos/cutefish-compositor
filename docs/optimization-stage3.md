# Third optimization series

This series continues the second reviewed optimization wave. It does not
change the default animation, display layout, power profile or appearance
policy.

- The startup-only, opt-in `--adaptive-glass-quality` can reduce capture
  density for tracked large glass lenses while preserving conservative
  damage/support bounds and cache identity. Opaque materials retain their
  no-live-backdrop policy, ordinary blur and unaffected capture paths retain
  their existing quality. See [the exact quality scope](adaptive-glass-quality.md).
- The menu bar's D-Bus menu model ignores layout updates for IDs it has not
  discovered and removes queued IDs when an item disappears. Known updates
  are still coalesced in the existing turn; initial discovery and valid menu
  updates are not suppressed. This is not a new global throttling or network
  policy.
- Surface-owned blur, glass or rounded/subtree visual effects veto plane
  promotion when required to preserve their composition; effective opaque
  policy is honored. Unaffected candidates keep the existing guarded path
  and driver fallback.
- Opt-in `--stats-interval-ms` diagnostics and bounded draw-completion
  percentiles separate accepted unique kernel callbacks, unclassified/stale
  native-epoch events, callback-only skips and lost flip timeouts. The
  elapsed draw-completion duration includes CPU/driver/queue time and is
  neither GPU-only execution time nor physical presentation latency. See
  [field definitions](performance.md#optional-drm-scheduling-telemetry);
  periodic logging is disabled by default.
- A refresh-only native modeset can retain the already confirmed,
  compositor-owned full-output primary buffer and its render target. The
  route must be idle, fixed-refresh, nonsecure, capture-free, native and
  otherwise compatible. TEST_ONLY and native modeset validation remain;
  only a rejected retained TEST_ONLY permits retry with a fresh allocation.
  Retained-buffer success and confirmed compensation rebase the scheduler
  and native sequence epoch and demand a subsequent genuine frame; a
  blocking modeset of the retained image is not new presentation feedback.
  A rejected or invalidated real transaction is not retried blindly.
  Uncertain hint/ownership requires native recovery. The existing fresh
  allocation compensation path still uses the prior fixed scheduler pacing
  (its native sequence/presentation epoch is invalidated). This wave does
  not redesign that path and makes no claim that a compensating modeset
  constitutes physical presentation.

Opting out of adaptive glass requires restarting without the option.
Other changes have conservative fallback where applicable and no additional
runtime knob; revert the related source commits together with their tests
if needed. No automatic refresh-rate selection, VRR enable, FIFO/commit-timing
integration, new idle/DPMS policy or per-frame file-tracing interface is
offered by this wave.

Window appearance is deliberately unchanged. Maximized windows ordinarily
leave a work-area boundary, title bar or other shell chrome, and do not
become a fullscreen primary merely by losing rounded corners. The global
animation guard remains until animation progress and retirement no longer
depend on painting a particular output. Transparent shell overlays still
require a native scanout-compatible buffer, verified blend/z-order plane
properties and a complete atomic stack validated on actual hardware; a
planner-only change would not establish these capabilities.

Software drawing, deterministic tests, a synthetic KMS request and isolated
protocol tests are distinct from a physical monitor or driver test. They
do not establish battery savings, panel behavior, native plane promotion or
end-to-end latency. Evaluate on hardware using the
[paired measurement guide](performance.md), including real refresh-only
switches, fallback on mode rejection, multiple independent outputs, capture,
secure transitions, DPMS/suspend and visual fidelity across lens sizes.
