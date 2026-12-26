# Experimental backdrop scratch cache soft cap

`--backdrop-scratch-cache-mib N` (integer 0–4096, default 0) controls retained
scratch texture estimates across all outputs sharing the EGL renderer. Zero
disables the additional expiry policy; for example, run with
`--backdrop-scratch-cache-mib 96` when evaluating memory/latency tradeoffs.

This is **not** a hard VRAM limit, total renderer memory limit or reduction in
the allocations needed to draw a single frame. The compositor accounts only
for its own texture objects, using the existing `GlTexture::bytes()` estimate
(including estimated mip levels). Driver alignment, compression, deferred
retirement and other GPU or shared-memory allocations are not measured.

After an ordinary completed composition frame, older scratch sets are eligible
for additional least-recently-used expiry under the cap. Sets used in that
frame or its immediate predecessor are protected. Sets still matching a
retained backdrop on any output and anonymous sets (without known owners) are
also protected. An oversized protected working set therefore may exceed the
cap. The cap policy never evicts retained backdrop results, masks, or the
opaque backdrop. The existing size-count, frame-age, and idle-release policies
are unchanged. No new timer, repaint or GPU wait is requested.

The on-demand `org.cutefish.WindowDebug1.MemoryStats` report appends these
keys after the existing memory lines:

- `backdrop owned estimate bytes:` live owned scratch, mask, kept and opaque
  texture byte estimates. These are a subset of the existing GL owned usage,
  not additional memory.
- `backdrop scratch cap:` configured byte cap, last completed composition
  frame's retained scratch bytes and protected overage (zero if disabled),
  cap-only evicted set/byte estimates for that frame and cumulative totals
  for the lifetime of the filter. The last-frame snapshot is distinct from
  the live estimate, since ordinary idle cleanup may occur after a frame.

Use an A/B workload with repeated resizes, mixed glass sizes and multiple
outputs before choosing a value. A cap can cause later texture recreation,
offsetting memory savings with allocation or rendering overhead. Nothing
changes the existing damage/presentation or scanout contract.
