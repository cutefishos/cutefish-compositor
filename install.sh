#!/usr/bin/env bash
# cutefish-compositor fork — one-line installer.
#
#   curl -fsSL https://raw.githubusercontent.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes/main/install.sh | bash
#
# Clones this fork, bootstraps a local sysroot of build dependencies (the
# system is not modified for building), builds Release and installs to /usr
# with sudo. Re-running updates the checkout in place. The
# cutefish-compositor apt package is then held so upgrades do not overwrite
# the fork build (undo with: sudo apt-mark unhold cutefish-compositor).
#
# Overrides: CUTEFISH_FORK_HOME (work directory), CUTEFISH_FORK_REPO,
# CUTEFISH_FORK_BRANCH.  --build-only stops before installing.
# --uninstall removes the apt hold, reinstalls the distro package and
# deletes the work directory (source, build and sysroot).
set -euo pipefail

WORKDIR="${CUTEFISH_FORK_HOME:-${XDG_DATA_HOME:-$HOME/.local/share}/cutefish-compositor-fork}"
SRC="$WORKDIR/src"
SYSROOT="$WORKDIR/sysroot"
DEBDIR="$WORKDIR/debs"
BUILD="$WORKDIR/build"
REPO_URL="${CUTEFISH_FORK_REPO:-https://github.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes.git}"
BRANCH="${CUTEFISH_FORK_BRANCH:-main}"

SKIP_INSTALL=0
UNINSTALL=0
case "${1:-}" in
    --build-only) SKIP_INSTALL=1 ;;
    --uninstall) UNINSTALL=1 ;;
    --help | -h)
        echo "Usage: install.sh [--build-only|--uninstall]"
        echo "Work directory: $WORKDIR (override with CUTEFISH_FORK_HOME)"
        exit 0
        ;;
    "") ;;
    *)
        echo "Unknown argument: $1" >&2
        exit 2
        ;;
esac

step() { printf '\n==> %s\n' "$*"; }

# --- Uninstall ------------------------------------------------------------------
# Runs before anything is fetched or built.
if [ "$UNINSTALL" = "1" ]; then
    case "$WORKDIR" in
        "" | "/" | "$HOME")
            echo "Refusing to delete work directory: $WORKDIR" >&2
            exit 1
            ;;
    esac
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
    exit 0
fi

# --- 1. Source ------------------------------------------------------------------
step "Fetching fork source ($REPO_URL @ $BRANCH)"
if [ -d "$SRC/.git" ]; then
    git -C "$SRC" fetch --depth 1 origin "$BRANCH" >/dev/null 2>&1 || git -C "$SRC" fetch origin "$BRANCH"
    git -C "$SRC" reset --hard FETCH_HEAD >/dev/null
else
    rm -rf "$SRC"
    git clone --depth 1 --branch "$BRANCH" "$REPO_URL" "$SRC"
fi

# --- 2. Sysroot of build dependencies -------------------------------------------
if [ ! -x "$SYSROOT/usr/bin/cmake" ]; then
    step "Bootstrapping build dependencies into $SYSROOT (first run only)"
    mkdir -p "$DEBDIR" "$SYSROOT"
    cat > "$WORKDIR/fetch_sysroot.py" <<'PYEOF'
import glob, os, re, subprocess

DEBDIR = os.environ["DEBDIR"]
SYSROOT = os.environ["SYSROOT"]

SEEDS = [
    "cmake", "pkgconf", "libwayland-dev", "wayland-protocols", "libdrm-dev",
    "libgbm-dev", "libegl-dev", "libgles-dev", "libxkbcommon-dev",
    "libinput-dev", "libudev-dev", "libseat-dev", "libharfbuzz-dev",
    "libfreetype-dev", "libfontconfig-dev", "libicu-dev", "libxcb1-dev",
    "libxcb-composite0-dev", "libxcb-xfixes0-dev", "libxcb-shape0-dev",
    "libxcb-sync-dev", "libpam0g-dev", "libsystemd-dev",
    "libpipewire-0.3-dev", "libglib2.0-dev", "libgtest-dev",
    "gettext", "gettext-base", "libunistring5",
]
env = dict(os.environ, LC_ALL="C")

def run(args, **kw):
    return subprocess.run(args, env=env, capture_output=True, text=True, **kw)

out = run(["apt-cache", "depends", "--recurse", "--no-recommends",
           "--no-suggests", "--no-conflicts", "--no-breaks", "--no-replaces",
           "--no-enhances"] + SEEDS).stdout
names = set(SEEDS)
for line in out.splitlines():
    tok = line.strip()
    if re.fullmatch(r"[a-z0-9][a-z0-9+.\-]*", tok):
        names.add(tok)
print(f"closure: {len(names)} packages")

for name in sorted(names):
    if glob.glob(os.path.join(DEBDIR, name + "_*.deb")):
        continue
    run(["apt-get", "download", name], cwd=DEBDIR)

for deb in sorted(glob.glob(DEBDIR + "/*.deb")):
    subprocess.run(["dpkg-deb", "-x", deb, SYSROOT], capture_output=True)
print("extracted into", SYSROOT)
PYEOF
    DEBDIR="$DEBDIR" SYSROOT="$SYSROOT" python3 "$WORKDIR/fetch_sysroot.py"
fi
ln -sf pkgconf "$SYSROOT/usr/bin/pkg-config"
for f in /usr/lib/x86_64-linux-gnu/libcutefish-*-client.so.1.0; do
    [ -e "$f" ] || continue
    ln -sf "$f" "$SYSROOT/usr/lib/x86_64-linux-gnu/$(basename "$f")"
done
CLIENTS_CMAKE="$SYSROOT/usr/lib/x86_64-linux-gnu/cmake/CutefishClients"
if [ ! -f "$CLIENTS_CMAKE/CutefishClientsConfig.cmake" ] \
        && [ -d /usr/lib/x86_64-linux-gnu/cmake/CutefishClients ]; then
    mkdir -p "$SYSROOT/usr/lib/x86_64-linux-gnu/cmake"
    cp -r /usr/lib/x86_64-linux-gnu/cmake/CutefishClients \
          "$SYSROOT/usr/lib/x86_64-linux-gnu/cmake/"
    sed -i 's|/usr/include/pipewire-0.3|${_IMPORT_PREFIX}/include/pipewire-0.3|g; s|/usr/include/spa-0.2|${_IMPORT_PREFIX}/include/spa-0.2|g' \
        "$CLIENTS_CMAKE"/*.cmake
fi

# --- 3. Configure + build ---------------------------------------------------------
export PATH="$SYSROOT/usr/bin:$PATH"
export LD_LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
export PKG_CONFIG_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu/pkgconfig:$SYSROOT/usr/share/pkgconfig"
CMAKE_BIN="$SYSROOT/usr/bin/cmake"
[ -x "$CMAKE_BIN" ] || CMAKE_BIN=cmake

step "Configuring (Release, prefix /usr)"
"$CMAKE_BIN" -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DCutefishClients_DIR="$CLIENTS_CMAKE"

step "Building"
"$CMAKE_BIN" --build "$BUILD" -j"$(nproc)" --target \
    cutefish-compositor cutefish-displayctl cutefish-screenshot \
    cutefish-compositor-translations

# The CMake target expects system PAM headers; build it against the sysroot's.
step "Building cutefish-auth-helper"
g++ -O3 -DNDEBUG -std=c++20 -I"$SYSROOT/usr/include" \
    "$SRC/src/auth/auth_helper.cpp" -o "$BUILD/cutefish-auth-helper" \
    -L"$SYSROOT/usr/lib/x86_64-linux-gnu" -lpam

if [ "$SKIP_INSTALL" = "1" ]; then
    step "Build only: skipping install (binary in $BUILD)"
    exit 0
fi

# --- 4. Install ---------------------------------------------------------------------
step "Installing to /usr (sudo password may be asked)"
# A running compositor cannot be overwritten in place; rename over it.
sudo install -m 0755 "$BUILD/cutefish-compositor" /usr/bin/cutefish-compositor.new
sudo mv /usr/bin/cutefish-compositor.new /usr/bin/cutefish-compositor
sudo env LD_LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu" \
    "$CMAKE_BIN" --install "$BUILD"
sudo apt-mark hold cutefish-compositor >/dev/null 2>&1 || true

step "Installed. Log out and back in for the new compositor to start."
