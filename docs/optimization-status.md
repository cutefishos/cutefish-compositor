# Rendering and energy optimization scope

This first series starts at upstream `1140e1204f21f9ba75d1221a5c87db1da2d8cf66`. It
keeps the existing on-demand scheduler, atomic KMS validation and composition
fallback, damage tracking, kept backdrops and explicit synchronization.
It adapts the supplied energy plan and its revised optimization patch (SHA-256
`61eba3915c2e478c9995eb67f11cb717a0ac1fa84ee5e9a252cbfb606a497f69`);
the prototype was not applied verbatim.

| Work package | Included in this series | Deliberately left for a separate change |
| --- | --- | --- |
| W1 – build and measurement | Optimized single-config default; checked opt-in codegen, IPO, CPU target and GCC PGO options; paired energy/CPU experiment driver | ThinLTO-specific tuning, Clang PGO, BOLT and physical energy/per-frame performance results |
| W2 – idle | No repaint for a truly empty commit; visible callback-only demand can progress without drawing or flipping. Dirty buffer ownership, outstanding presentation, pending in-flight callbacks and actual scene damage still take the draw path. An attachment replacing a scanned-out buffer invalidates all affected outputs. | FIFO/commit-timing, content type and tearing control, single-pixel buffer and new buffer-format or protocol versions |
| W3 – scanout | Per-output eligibility and coordinates on independent native destinations. Exact native extent, normal transform, no capture, compositor scene eligibility and KMS validation stay required. | Promotion in mirrored, rotated, fitted or inexact fractional configurations; scene-local animation exemption (the global guard protects animation retirement); extra alpha-plane promotion and changes to window appearance |
| W4 – pacing | Refresh-grid target decorative cadence, explicit cap override, live deadline changes, inherited policy on all active DRM devices; spontaneous GPU boost needs three nearby compositor frames instead of two (announced animations still boost immediately). | VRR, refresh-mode policy and cheap modesets, new DPMS/idle policy and GPU-driver power measurements |
| W5 – quality | Optional Power Profiles/UPower integration with startup override and reversible Saver solid materials, including the dock. Full and Balanced keep the appearance settings. | Live animation-duration changes, appearance redesign and additional quality tiers |
| W6 – GPU | Skip lens mathematics only in the provably flat interior of the glass shader. | Area-dependent render quality, GL state changes, blur pass/VRAM changes and DMA-BUF import caching |
| W7 – CPU | Reuse bounded, empty damage traversal storage; invalidate cached sibling-range probes on range changes. The backdrop policy participates in damage cache identity. | Replacing damage history containers, broader tree-walk elimination, global repaint/input coalescing and other shell hot paths |
| W8 – hygiene | Focused regression coverage for the changes above | Cursor KMS changes, suspend boost redesign, night-light changes and new sanitizer CI infrastructure |

The cadence cap is a target average on a physical refresh grid, not a hard
maximum on every inter-frame interval or a display mode switch. Only positively
identified in-render decorative scene continuations are paced; clients, input,
drags, secure/forced and unclassified work retain the display's normal
scheduling. Some decorative work also uses the normal repaint route.

Power profile settings are described in [Power quality](power-quality.md).
Build switches and paired experiment instructions are in
[Comparing compositor builds](performance.md). Benchmarks that access a real
DRM card require a dedicated disposable login and seat; use the documented
isolation path for headless measurements, never an unisolated retry.

Use `[Power] Quality=full` and `--frame-rate-cap-hz=0` to restore normal
appearance policy and native decorative cadence. Explicit CMake build types
and disabling optional codegen switches keep the chosen toolchain baseline.
For the correctness-sensitive W2/W3/W6/W7 changes there is no extra runtime
switch; revert the relevant reviewed source commits together with their tests
if a regression is found.

Regression tests cover logical scheduling, ownership and scene decisions.
A fake KMS device or a software GL execution cannot establish real plane
availability, panel cadence, latency, visual quality across drivers, or battery
life. Release qualification should compare identical optimized baseline and
candidate builds on relevant Intel/AMD/NVIDIA hardware, including idle,
animation/input, fullscreen video, two independent displays, fractional
scaling, capture and suspend/resume. Report results for that exact
configuration; do not infer percentages from code changes alone.
