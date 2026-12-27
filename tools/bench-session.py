#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Hold one compositor for a fixed time following its --ready-fd notification."""
import argparse
import os
from pathlib import Path
import pwd
import select
import subprocess
import sys


def one_session(binary, seconds, device, demo):
    readfd, writefd = os.pipe()
    cmd = [str(binary.resolve()), "--socket", "cutefish-bench", "--ready-fd", str(writefd)]
    cmd += ["--drm-device", str(device)] if device else ["--no-drm"]
    if demo:
        cmd.append("--wm-demo-script")
    try:
        proc = subprocess.Popen(cmd, pass_fds=(writefd,))
    finally:
        os.close(writefd)
    try:
        if not select.select([readfd], [], [], 20)[0] or os.read(readfd, 1) != b"R":
            sys.exit("compositor did not report ready")
        try:
            status = proc.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            proc.terminate()
            if proc.wait(timeout=8) != 0:
                sys.exit("compositor failed to stop cleanly")
        else:
            sys.exit(f"compositor exited before the scenario finished ({status})")
    finally:
        os.close(readfd)
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("binary", type=Path)
    p.add_argument("--seconds", type=int, default=60)
    p.add_argument("--demo", action="store_true", help="enable the compositor's scripted WM demo")
    p.add_argument("--dedicated-drm-device", type=Path, help="real DRM card on an unused test seat")
    p.add_argument("--disposable-account", action="store_true",
                   help="confirm this is a disposable benchmark login; required for real DRM")
    p.add_argument("--inside-bus", action="store_true", help=argparse.SUPPRESS)
    args = p.parse_args()
    if args.seconds <= 0:
        p.error("--seconds must be positive")
    if os.geteuid() == 0:
        p.error("run as an unprivileged benchmark user")
    if args.dedicated_drm_device:
        if not args.disposable_account or os.getenv("DISPLAY") or os.getenv("WAYLAND_DISPLAY"):
            p.error("real DRM requires --disposable-account on an unused test seat, not a desktop")
    if args.inside_bus:
        if os.environ.get("_CUTEFISH_BENCH_WORKER") != "1":
            p.error("internal worker must be launched by the benchmark driver")
        return one_session(args.binary, args.seconds, args.dedicated_drm_device, args.demo)

    source = Path(__file__).resolve()
    binary = args.binary.resolve(strict=True)
    # The toolkit resolves paths through passwd and /run/user/<uid>, NOT just
    # HOME and XDG_RUNTIME_DIR. Headless runs use the same mount/user/PID
    # isolation as the test suite. There is no unisolated retry.
    env = {k: v for k, v in os.environ.items() if k not in {
        "DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DBUS_SESSION_BUS_ADDRESS",
        "DBUS_STARTER_ADDRESS", "DBUS_STARTER_BUS_TYPE", "SSH_AUTH_SOCK", "XAUTHORITY",
        "GNOME_KEYRING_CONTROL", "PIPEWIRE_REMOTE", "PIPEWIRE_RUNTIME_DIR", "PULSE_SERVER"}}
    env["_CUTEFISH_BENCH_WORKER"] = "1"
    inner = [sys.executable, str(source), str(binary), "--inside-bus", "--seconds", str(args.seconds)]
    if args.demo:
        inner.append("--demo")
    if args.dedicated_drm_device:
        inner += ["--dedicated-drm-device", str(args.dedicated_drm_device.resolve()), "--disposable-account"]
    cmd = ["dbus-run-session", "--", *inner]
    if not args.dedicated_drm_device:
        if not hasattr(os, "unshare"):
            p.error("headless isolation requires Linux Python 3.12+ with os.unshare; refusing to launch")
        isolate = source.parents[1] / "tests/isolate.py"
        home = Path(pwd.getpwuid(os.getuid()).pw_dir).resolve()
        for path in (source, binary):
            if path.is_relative_to(home) and path.relative_to(home).parts[0].startswith("."):
                p.error("keep the benchmark checkout and binaries outside hidden home directories")
        cmd = [sys.executable, str(isolate), "--keep", str(source.parent),
               "--keep", str(binary.parent), "--", *cmd]
    # isolate.py retains the caller's working directory; do not retain the
    # caller's personal trees. Real DRM intentionally uses the disposable
    # account's actual config/state/runtime and its pre-authorized seat.
    return subprocess.run(cmd, cwd="/", env=env).returncode


if __name__ == "__main__":
    sys.exit(main())
