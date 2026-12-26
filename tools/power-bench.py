#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run a caller-supplied compositor workload against A and B; never change the host."""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def executable(name):
    p = Path(name).resolve(strict=True)
    if not p.is_file() or not os.access(p, os.X_OK):
        raise ValueError(f"{p} is not executable")
    return p


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def sensor(path):
    value = int(path.read_text().strip())
    if value < 0:
        raise ValueError(f"negative reading from {path}")
    return value


def stop_group(proc):
    # Each run is a new process group; never signal the desktop session.
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(proc.pid, sig)
        except ProcessLookupError:
            break
        if sig == signal.SIGTERM:
            time.sleep(0.1)
    proc.wait()


def perf_counts(path):
    result = {}
    for line in path.read_text().splitlines():
        fields = line.split(";")
        if len(fields) >= 3 and fields[2] in ("cycles:u", "instructions:u"):
            # Unsupported, denied or uncounted events must not look like zero.
            result[fields[2]] = int(fields[0].strip())
    if set(result) != {"cycles:u", "instructions:u"}:
        raise ValueError("perf did not return both requested counters")
    return result


def measure(args, binary, perf_path):
    cmd = [str(args.driver), str(binary), *args.driver_args]
    if args.perf:
        cmd = [shutil.which("perf"), "stat", "--no-big-num", "-x", ";", "-o", str(perf_path),
               "-e", "cycles:u,instructions:u", "--", *cmd]
    path = args.energy_uj or args.power_uw
    previous = sensor(path) if path else 0
    t0 = last = time.monotonic_ns()
    joules = 0.0
    proc = subprocess.Popen(cmd, start_new_session=True, env={**os.environ, "LC_ALL": "C"})
    try:
        while True:
            try:
                status = proc.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                status = None
            reading = sensor(path) if path else 0
            now = time.monotonic_ns()
            if args.energy_uj:
                if reading < previous:
                    raise ValueError("energy counter wrapped or reset; discard this run")
                joules += (reading - previous) / 1e6
            elif args.power_uw:
                # The source is already a device-averaged microwatt reading.
                joules += ((previous + reading) / 2e6) * ((now - last) / 1e9)
            previous, last = reading, now
            if status is not None:
                if status:
                    raise RuntimeError(f"workload exited with status {status}")
                break
            if (now - t0) / 1e9 >= args.timeout:
                raise RuntimeError(f"workload exceeded {args.timeout}s")
    finally:
        stop_group(proc)
    seconds = (last - t0) / 1e9
    if args.perf:
        return {"elapsed_s": seconds, "perf_user": perf_counts(perf_path)}
    if joules <= 0:
        raise ValueError("sensor did not register any energy; no usable measurement")
    return {"elapsed_s": seconds, "joules": joules, "mean_watts": joules / seconds}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--baseline", required=True, type=executable)
    p.add_argument("--candidate", required=True, type=executable)
    p.add_argument("--driver", required=True, type=executable)
    p.add_argument("--scenario", required=True, help="name of the fixed workload")
    p.add_argument("--pairs", type=int, default=4, help="A/B pairs, alternating AB and BA")
    p.add_argument("--timeout", type=int, default=180, help="per-run timeout in seconds")
    p.add_argument("--output", required=True, type=Path, help="new JSONL file; never overwritten")
    selectors = p.add_mutually_exclusive_group(required=True)
    selectors.add_argument("--energy-uj", type=Path, help="one powercap energy_uj counter")
    selectors.add_argument("--power-uw", type=Path, help="one hwmon power*_average sensor")
    selectors.add_argument("--perf", action="store_true", help="perf user cycles/instructions only")
    p.add_argument("driver_args", nargs=argparse.REMAINDER, help="after --, arguments for the driver")
    args = p.parse_args()
    if args.driver_args[:1] == ["--"]:
        args.driver_args = args.driver_args[1:]
    if args.pairs < 1 or args.timeout < 1:
        p.error("--pairs and --timeout must be positive")
    if args.perf and not shutil.which("perf"):
        p.error("perf was requested but was not found")
    path = args.energy_uj or args.power_uw
    if path:
        sensor(path)
    binaries = {"A": args.baseline, "B": args.candidate}
    with args.output.open("x", encoding="utf-8") as output, tempfile.TemporaryDirectory() as tmp:
        def record(**data):
            print(json.dumps(data, sort_keys=True), file=output, flush=True)
        record(type="setup", version=1, started_utc=datetime.datetime.now(datetime.timezone.utc).isoformat(),
               scenario=args.scenario, kernel=platform.release(), machine=platform.machine(),
               binaries={k: {"path": str(v), "sha256": digest(v)} for k, v in binaries.items()},
               driver_sha256=digest(args.driver), driver=str(args.driver), driver_args=args.driver_args,
               sensor=str(path.resolve()) if path else None, metric="perf-user" if args.perf else
               ("energy-counter" if args.energy_uj else "sampled-power"), pairs=args.pairs)
        for i in range(args.pairs):
            for name in ("BA" if i % 2 else "AB"):
                try:
                    result = measure(args, binaries[name], Path(tmp) / "perf.csv")
                except (OSError, ValueError, RuntimeError, KeyboardInterrupt) as e:
                    record(type="error", pair=i + 1, binary=name, error=str(e) or "interrupted")
                    raise
                record(type="measurement", pair=i + 1, binary=name, **result)
        record(type="complete", runs=2 * args.pairs)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        sys.exit(f"power-bench: {error}")
