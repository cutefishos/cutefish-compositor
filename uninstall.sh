#!/usr/bin/env bash
# cutefish-compositor fork — uninstaller.
#
#   curl -fsSL https://raw.githubusercontent.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes/main/uninstall.sh | bash
#
# Removes the apt hold placed by install.sh, reinstalls the distro
# cutefish-compositor package in place of the fork build and deletes the
# work directory (source, build and sysroot). If the distro package cannot
# be reinstalled the fork build is left in place and the script fails
# instead of leaving the system without a compositor.
set -euo pipefail

WORKDIR="${CUTEFISH_FORK_HOME:-${XDG_DATA_HOME:-$HOME/.local/share}/cutefish-compositor-fork}"

case "${1:-}" in
    --help | -h)
        echo "Usage: uninstall.sh"
        echo "Work directory removed: $WORKDIR (override with CUTEFISH_FORK_HOME)"
        exit 0
        ;;
    "") ;;
    *)
        echo "Unknown argument: $1" >&2
        exit 2
        ;;
esac

case "$WORKDIR" in
    "" | "/" | "$HOME")
        echo "Refusing to delete work directory: $WORKDIR" >&2
        exit 1
        ;;
esac

step() { printf '\n==> %s\n' "$*"; }

step "Removing the apt hold and reinstalling the distro package"
sudo apt-mark unhold cutefish-compositor >/dev/null 2>&1 || true
if ! sudo apt-get install -y --reinstall cutefish-compositor; then
    echo "Could not reinstall the distro cutefish-compositor package;" >&2
    echo "the fork build is left in place. Re-hold it with:" >&2
    echo "  sudo apt-mark hold cutefish-compositor" >&2
    exit 1
fi

step "Deleting work directory $WORKDIR"
rm -rf "$WORKDIR"

step "Uninstalled. Log out and back in for the distro compositor to start."
