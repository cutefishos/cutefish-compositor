# Second optimization series

This series extends the first reviewed optimization wave with focused changes
that retain the original composition fallback and fixed refresh scheduler.

- Clipboard history snapshots are serialized on the ordered file worker.
  Existing ordering and persistence semantics remain important; this is not
  a change to the clipboard retention policy.
- The draw path skips the GL viewport query when no clip or outline requires
  it. Clipped/outlined paths retain their existing viewport handling.
- An opt-in `--backdrop-scratch-cache-mib` soft cap adds historical scratch
  expiry and estimated memory counters. Zero (the default) keeps the earlier
  cache behavior. Current/previous, cross-output-kept and anonymous scratch
  sets are protected, so overage is possible; it is not a hard or total GPU
  memory limit. See [the cache scope and measurement guidance](backdrop-scratch-cache.md).
- Wayland single-pixel-buffer v1 creates immutable premultiplied 1×1 buffers.
  Existing viewporter scaling is used. Committed cached subsurface attachments
  retain their storage until applied/replaced/destroyed even when the client
  destroys its wl_buffer; this does not create writable capture storage or an
  explicit-sync/DMA-BUF attachment.
- DRM modesets explicitly establish fixed refresh when the CRTC exposes
  `VRR_ENABLED`; diagnostics distinguish connector capability from the last
  accepted hint. Compensation restores the confirmed old owned hint, never an
  invented value. Loss of a confirmed enabled-route hint requires reprobe.
  Adaptive VRR is not enabled by this series.
- Successful hardware cursor moves to an identical native position can be
  deduplicated. Failure, image/hotspot/tint changes, hide and accepted native
  modesets/compensation invalidate that knowledge. TEST_ONLY does not.
- Wayland content-type v1 is advisory metadata applied on surface commit.
  Video/game hints prioritize already eligible, non-overlapping opaque
  overlay candidates without changing paint order or window appearance.
  Per-output origin, conservative raster coverage, blur, clipping, global
  animation guard, security/capture restrictions and KMS TEST_ONLY/fallback
  remain in force. A preferred surface is not guaranteed an actual hardware
  plane; the display driver decides whether the configuration is acceptable.

No hardware refresh-rate switch, adaptive-refresh enable, asynchronous
tearing or new privilege is added. Regression coverage includes these
semantics and the interaction between media priority and nonzero output
origins. A test that checks scene eligibility or fake KMS cannot establish
driver support, physical VRR, cursor latency, GPU power or battery savings.
See the first series [scope](optimization-status.md) and
[measurement guide](performance.md).
