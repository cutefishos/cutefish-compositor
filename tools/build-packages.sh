#!/usr/bin/env bash
# Run in the checked-out, patched compositor, with its integrated Crystal Glass and Debian packaging.
set -euo pipefail
export DEB_BUILD_OPTIONS="parallel=${BUILD_JOBS:-4} nocheck"
dpkg-buildpackage --build=binary --no-sign
mkdir -p /packages
for package in ../cutefish-compositor_*.deb; do
    verify-package "$package"
    dpkg-deb --contents "$package"
    cp "$package" /packages/
done
