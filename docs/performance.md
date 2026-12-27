# Comparing compositor builds

The single-config default is `RelWithDebInfo`. An explicit build type (including
`Debug`) or a multi-config generator keeps its own choice. To compare code
changes rather than `-O0` against `-O2`, build **both** revisions with the same
compiler and configuration. A default change is not a measured speedup.

| Opt-in | Meaning |
| --- | --- |
| `CUTEFISH_OPTIMIZE=ON` | Try `-fno-plt` for optimized C++ compilations only. |
| `CUTEFISH_LTO=ON` | Ask CMake for compiler/linker IPO in Release, RelWithDebInfo and MinSizeRel; configuration fails if unsupported. This does not imply ThinLTO. |
| `CUTEFISH_MARCH=v2/v3/native` | Optimized x86-64 builds only. Empty leaves the distribution baseline alone. v2/v3 exclude older CPUs; native is for the local machine, not redistribution or cross builds. |
| `CUTEFISH_PGO=generate/use` | GCC C and C++ only; use one absolute `CUTEFISH_PGO_PROFILE` and the same single-config build directory in both phases. |

For a GCC PGO experiment on a dedicated workstation:

```sh
# Use a fresh profile directory for every revision/toolchain/configuration.
profile="$PWD/pgo-data"
cmake -S . -B build-pgo -DCMAKE_BUILD_TYPE=Release \
  -DCUTEFISH_PGO=generate -DCUTEFISH_PGO_PROFILE="$profile"
cmake --build build-pgo --target cutefish-compositor
# Train this exact executable on representative scenarios; shut it down cleanly.
# Then reconfigure, keeping the build dir, compiler, source and profile path:
cmake -S . -B build-pgo -DCUTEFISH_PGO=use
cmake --build build-pgo --target cutefish-compositor
```

The use phase rejects missing translation-unit profiles rather than silently
reporting an untrained build. Train any other target before requesting it under
PGO. Do not ship a training binary. BOLT and Clang PGO are not implemented here.

## Build and test preflight

Use the dependencies in the [project README](../README.md) and the upstream
[package recipe](https://github.com/cutefishos/packaging/blob/main/debian/cutefish-compositor/debian/control).
Besides CMake ≥3.22 and C++20, the project needs the CutefishToolkit and
CutefishClients CMake packages, Wayland ≥1.23, wayland-protocols ≥1.39,
wayland-scanner and the EGL/GLES/GBM/DRM, input, text and system libraries.
For tests, GTest, a session bus and a working unprivileged user namespace
environment are required. Use a disposable test system; do not weaken desktop
security settings to run the tests.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build -N                 # verify the expected tests were registered
ctest --test-dir build --output-on-failure -LE timing
```

This project already calls the upstream reusable CI on main pushes, PRs and
manual dispatch. It builds dependencies (including Skia for Toolkit and PDFium
for Framework), selects **Release**, then runs CTest excluding timing in a
disposable Debian 13 environment. A successful mock KMS/llvmpipe test is not a
hardware or battery result.

## A/B runner (Linux, Python ≥3.11; headless session driver ≥3.12)

Start with two verified executables and a fixed workload. The supplied
`bench-session.py` uses the existing test namespace launcher (isolated account home and
/run/user, except explicitly retained source/build trees) for headless runs,
and a fresh session bus for each run. It does not fall back if namespaces
are unavailable. The headless launcher requires Linux Python ≥3.12 with
`os.unshare`; use that interpreter for the driver. Place the checkout and binaries outside private home
directories (not in /tmp, which the launcher masks). It waits for the compositor's ready byte, holds the scenario for
the selected time, then requires a clean shutdown. By default it uses
`--no-drm`, which tests the server, **not GPU scanout, panel power or displayed
frame rate**. `--demo` passes the compositor's WM demo flag; verify the workload
actually draws on the test seat.

Example on a **dedicated, otherwise idle hardware test seat with a disposable login** (verify the sensor
and card names on that machine; do not run against an active desktop):

```sh
tools/power-bench.py --baseline /path/to/A --candidate /path/to/B \
  --driver tools/bench-session.py --scenario drm-idle-60s --pairs 4 \
  --energy-uj /sys/class/powercap/intel-rapl:0/energy_uj --output idle.jsonl \
  -- --seconds 60 --dedicated-drm-device /dev/dri/card0 --disposable-account
```

Real DRM intentionally uses the disposable account's actual home, state,
/run/user, system bus and seat. Changing HOME/XDG variables alone does not
isolate Toolkit. Use the same known settings snapshot before A and B. Do not
use your normal account even if no DISPLAY environment variable is set.

For a headless CPU comparison omit the two DRM/account options and replace
`--energy-uj PATH` with `--perf`; this requires permitted `cycles:u` and
`instructions:u` counters. Alternatively use `--power-uw PATH` with a readable
hwmon `power*_average` sensor. RAPL measures that domain, not wall or panel
power. The hwmon mode samples device-reported averaged microwatts, integrates
them over elapsed time, and reports **estimated** energy. No source is silently
replaced by elapsed time; a denied counter, wrap/reset or failed workload
invalidates the run. No sudo, VT switching, remote calls or clock changes by
the harness.

Each pair uses the same driver/arguments and alternates AB then BA. Measurements
span the driver's full lifetime **including startup and teardown**, not just the
hold interval; do not call these steady-state watts. Perf covers the driver and
its child processes, not the GPU or whole machine. For steady-state work use
separately delimited traces, and never subtract a guessed startup cost. Use an
even number of pairs; report paired deltas and dispersion. Record kernel, GPU,
driver, CPU governor, power profile, display mode, cooling, monitor layout and
thermal settling time. Keep those fixed; run warm-up separately. The output
records SHA-256 of both binaries and driver; add identities of any client assets.
The JSONL is created exclusively. Only `type=complete` makes a series usable.
Arguments are recorded: do not pass secrets.

For fullscreen video, two displays, or dragging, supply a deterministic test
driver (`driver /absolute/compositor [args...]`) that starts and stops its own
clients, checks output visibility and exits nonzero if the scenario fails.
Compare real DRM statistics (presentations, direct scanout, missed slots) and
frame timings in addition to energy. No scenario establishes a target rate or
speedup until actually measured.

## Optional DRM scheduling telemetry

The existing output stats (logs on seat activity/exit and the existing
`org.cutefish.WindowDebug1.OutputStats` request) now also report:

| Field | Meaning |
| --- | --- |
| `draw-completion-samples` | Size of the scheduler's recent timing window, at most 60 measured draws. Empty after a mode-period change or suspension until new measurements arrive. |
| `draw-completion-p50-ms`, `draw-completion-p95-ms` | Nearest-rank percentiles of elapsed time from scheduler begin to observed draw completion (mapped GPU query/fence timestamp). This includes CPU/driver/queue time before the completion; it is neither pure GPU execution time nor presentation latency. `unavailable` if the window is empty. |
| `unique-completions` | Unique accepted DRM kernel-event callbacks, including modeset callbacks and virtual devices. A kernel callback does not guarantee physical refresh or scanout visibility. |
| `kernel-composited-events`, `kernel-direct-events`, `kernel-unclassified-events` | Partition of those callbacks: matched pending composited frame, matched pending direct frame, or no matching current-epoch pending-frame classification (including a blocking modeset or stale native epoch). |
| `kernel-overlay-events` | Subset of matched kernel events carrying more than one plane; not an additional total. |
| `callbacks-only-skips` | Subset of `skipped` answering frame callbacks without rendering/flipping. |
| `flip-timeouts` | Lost-event recovery; never counted as a unique kernel callback or a real presentation sample. |

Legacy `renders` counts attempted frame renders (possibly retried), while
`direct-scanout-frames` and `overlay-frames` count prepared/accepted plans
including queued frames, which may later be discarded. Legacy
`process-CPU-ms` is **whole-process** CPU time, not per-output work: don't sum
it across outputs. On an unsynced/virtual output the scheduler may estimate
landing for pacing; the new metrics do not fabricate a hardware timestamp.
A draw-completion sample may be available from a valid query/fence even on a
lost-event recovery.

For an explicitly instrumented run on a dedicated DRM test system, pass
`--stats-interval-ms=1000` to the compositor. The permitted positive range
is 1000–60000 integer milliseconds. The default and explicit zero leave periodic
logging disabled; `--no-drm` rejects a positive interval instead of silently
reporting fake output metrics. The periodic diagnostic uses the current DRM
outputs, including after hotplug, and stops at shutdown. Sorting at most
60 values happens only when stats are requested/logged; there is no new per-frame
file write, GPU query, synchronization or polling by default.

Take two snapshots from the same output lifetime and compare counter deltas;
output replacement resets its counters. The percentile window counts
samples rather than wall-clock duration, and excludes unmeasured/direct
frames. For honest power A/B set the same stats interval on both supporting
builds, or leave it off on both. Do not add periodic logging to only one
side of an idle-power comparison. This is not a benchmark result and does
not measure panel power, GPU execution time or physical VRR. A per-frame
file trace is intentionally deferred until its buffering/overhead is qualified.
