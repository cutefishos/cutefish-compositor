# Optional first-run native refresh preference

`--prefer-low-refresh-on-startup` is an experimental, default-off DRM option.
It is separate from the existing decorative frame-rate cap and never changes
modes in response to a battery/profile transition, normal hotplug or app event.
Headless/greeter and disabled or non-internal configurations are unaffected.
The independent `--experimental-vrr` startup option is mutually exclusive:
specifying both is a CLI error. A requested or admitted private adaptive
route cannot take part in a lower-refresh trial, even if its current internal
timing is Fixed; ordinary explicit layout operations remain independent.

At the first startup topology selection, an authoritatively resolved Saver
profile (including an explicit Saver setting) may prefer an enumerated lower
native progressive refresh of **one** independently driven internal panel. The
original selection must exceed 60 Hz; candidates must retain exactly the same
pixel dimensions and compatible native flags, have ordinary progressive
timings, and represent at least 59.900 Hz by the exact clock/totals ratio.
The lowest eligible refresh wins; ambiguous native mode identities, virtual,
foreign, fitted, mirrored, multi-output or transformed routes are not admitted.
Unknown EDID/physical size, tiled routes, and nonordinary clock flags also
suppress this narrow initial experiment. Preferred EDID metadata, the
available-mode list, scale and placement remain
unchanged.

This first rollout is deliberately conservative about prior intent: only an
absent `display.json` or strictly recognized v2 file with **both** history
objects empty qualifies. Any monitor or topology record, including unrelated,
invalid, disabled or legacy-alias entries, suppresses the policy. An unreadable,
nonregular, symlinked, malformed, unsupported or changing preference file also
suppresses or invalidates the trial. This prevents false claims of absence from
legacy identities or failed layout restoration. User updates and saved layouts
always use the existing path; the opt-in never saves a mode as user consent.

The original native request is preserved. The one-shot lower selection receives
an exact native TEST_ONLY trial. Only a definitive, still-authoritative rejected
native test allows the original request to enter the existing recovery planner;
it consumes one candidate round from that budget. Preparation, transfer,
invalidation and ambiguous failures do not authorize that alternative. If the
lower mode tests successfully, the exact selected mode is eligible for one
ordinary real commit under the same native epoch, seat, power and preference
authority. A failed actual commit never tries the original mode as a second
real commit. Preference/route changes between test and commit invalidate the
selection, including during the real transaction's own preparation and
TEST_ONLY immediately before its actual ioctl. A lost authority after an
accepted actual ioctl uses the existing truthful compensation/recovery path,
not a new alternative mode attempt. Compensation is permitted only if the
native route/seat/incarnation still authorizes it; a lost native route retains
actual accepted ownership and requires recovery, without a stale ioctl. Successful publication reports the actual selected mode; the policy
does not persist it or alter preferred/native metadata.

A lower scanout refresh is not a measured energy saving. The panel link,
driver, brightness, latency, visual smoothness and suspend/resume behavior
require physical A/B qualification on a real laptop. Run normal optimized
startup and opt-in startup with the same profile/content/brightness, confirm
actual native refresh, then compare repeated power and frame-timing samples.
No watt or performance claim is implied by TEST_ONLY acceptance, fake KMS or
headless tests. Disable the option and restart to restore the existing policy
(subject to explicit saved user preferences).
