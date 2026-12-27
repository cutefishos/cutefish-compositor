# Experimental half-density glass backdrop capture

Use `--adaptive-glass-quality` at compositor startup to evaluate a rendering
quality/performance tradeoff. Without that switch the ordinary capture-quality
policy (the blur sigma in device pixels) is unchanged.

Only glass lenses whose **nominal unclipped lens area exceeds 1,000,000 device
pixels**, and which would otherwise capture at full resolution, are captured
at half width and half height (rounded up). The tier is based on the lens, not
the output's visible crop, moving origin, capture halo, or shape-mask union.
Plain background blur is not changed; neither are glass captures already
reduced by their existing sigma policy. The opaque-backdrop mode does not
capture the live backdrop. Anonymous/presented draws without a surface owner
and any capture with a transformed source keep the old quality; a fresh
capture of a tracked surface can use the same tier without a retained scope.

A 2× reduction in each dimension can reduce the sampled capture/blur texture
area approximately 4×. This does **not** imply a 4× reduction in physical GPU
allocation, total frame cost, memory bandwidth or power. In particular the
fallback framebuffer capture can still be full-size, and the final glass
material is shaded at the output's resolution. Downsampling intentionally
loses high-frequency detail; judge the visual result before enabling it.
Moving or clipping a lens does not itself change the tier. Resizing or
changing the output scale across the threshold can change its appearance.

Damage uses the same nominal tier and an upper bound for the larger of the
two actual kernel densities after rounding. On a thin clipped capture, an
axis can remain at full density even while the other axis is halved; the
conservative logical sample/repaint reach protects partial redraws in this
case. The full capture is regenerated on a changed tier or backdrop policy,
not presented as a valid retained result from the old quality. This policy
is startup-only; no live setting or animation retiming is introduced.

Evaluate on the same physical machine and scene with and without the switch:
compare stable and resized lenses, localized backdrop changes, fractional
scale, and screenshots of fine detail/refraction. Record actual frame times,
pixel deltas and the existing owned texture estimate if useful. No default
threshold or physical GPU/power improvement is asserted without these
measurements. Restart without the switch to restore the previous policy.
