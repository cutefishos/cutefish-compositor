#!/usr/bin/env bash
# Run settings/D-Bus/EGL checks without the desktop's bus or configuration.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
build=$(realpath "${1:-$repo/build}")
test_home=$(mktemp -d)
trap 'rm -rf -- "$test_home"' EXIT
mkdir -p "$test_home"/{config,runtime,cache,data}
chmod 700 "$test_home/runtime"
unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET XAUTHORITY DBUS_SESSION_BUS_ADDRESS DBUS_STARTER_ADDRESS DBUS_STARTER_BUS_TYPE
export HOME="$test_home" XDG_CONFIG_HOME="$test_home/config" XDG_RUNTIME_DIR="$test_home/runtime"
export XDG_CACHE_HOME="$test_home/cache" XDG_DATA_HOME="$test_home/data" LIBGL_ALWAYS_SOFTWARE=1
exec_status=0
dbus-run-session -- python3 "$repo/tests/crystal-glass-dbus.py" \
  "$build/crystal-glass/crystal-glass-tests" || exec_status=$?
exit "$exec_status"
