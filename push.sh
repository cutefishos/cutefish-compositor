#!/usr/bin/env bash
# Build a prebuilt release from the current tree, push it, and publish it
# on GitHub with the tarball install.sh downloads.
#
#   ./push.sh                             # commit pending changes, then release
#   ./push.sh "fix(wm): bir şey"          # ... with this commit message
#   TAG=fork-2027.01.05 ./push.sh         # override the tag name
#
# Overrides: CUTEFISH_FORK_HOME (sysroot/staging home, as in install.sh),
# BUILD_DIR (default /tmp/opencode/cfc-build-release).
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"

WORKDIR="${CUTEFISH_FORK_HOME:-${XDG_DATA_HOME:-$HOME/.local/share}/cutefish-compositor-fork}"
SYSROOT="$WORKDIR/sysroot"
BUILD_DIR="${BUILD_DIR:-/tmp/opencode/cfc-build-release}"

step() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

command -v gh >/dev/null || die "gh not found"
gh auth status >/dev/null 2>&1 || die "gh is not logged in"
# With several remotes (origin is this fork, upstream is cutefishos) gh
# cannot pick a default repository, so name it explicitly everywhere.
REPO=$(git remote get-url origin | sed -E 's#.*github\.com[:/]##; s#\.git$##')
[ -n "$REPO" ] || die "cannot parse the origin remote"
[ -d "$SYSROOT/usr/lib/x86_64-linux-gnu/pkgconfig" ] \
    || die "no sysroot at $SYSROOT (see install.sh bootstrap)"

git fetch origin --tags >/dev/null 2>&1 || true
PREV_TAG=$(git tag -l 'fork-*' --sort=-v:refname | head -1 || true)

# --- Tag ---------------------------------------------------------------------
TAG="${TAG:-fork-$(date +%Y.%m.%d)}"
for suffix in "" b c d e f; do
    candidate="$TAG$suffix"
    git rev-parse -q --verify "refs/tags/$candidate" >/dev/null && continue
    gh release view "$candidate" --repo "$REPO" >/dev/null 2>&1 && continue
    TAG="$candidate"
    break
done
git rev-parse -q --verify "refs/tags/$TAG" >/dev/null && die "tag $TAG already exists"
gh release view "$TAG" --repo "$REPO" >/dev/null 2>&1 && die "release $TAG already exists"

# --- Commit pending changes --------------------------------------------------
if [ -n "$(git status --porcelain)" ]; then
    step "Committing pending changes"
    git add -A
    git commit -m "${1:-chore: local build $(date '+%Y-%m-%d %H:%M')}"
fi

# --- Point the installer at the new prebuilt ---------------------------------
step "Bumping install.sh prebuilt tag to $TAG"
sed -i "s|PREBUILT_TAG=\"\${CUTEFISH_FORK_TAG:-[^}]*}\"|PREBUILT_TAG=\"\${CUTEFISH_FORK_TAG:-$TAG}\"|" install.sh
if ! git diff --quiet -- install.sh; then
    git add install.sh
    git commit -m "chore(installer): point prebuilt fast path at $TAG"
fi

step "Pushing main"
git push origin main

# --- Build (Release) ---------------------------------------------------------
export PATH="$SYSROOT/usr/bin:$PATH"
export LD_LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu"
export LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
export PKG_CONFIG_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu/pkgconfig:$SYSROOT/usr/share/pkgconfig"

step "Configuring ($BUILD_DIR)"
cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF \
    -DCutefishClients_DIR="$SYSROOT/usr/lib/x86_64-linux-gnu/cmake/CutefishClients"

step "Building"
cmake --build "$BUILD_DIR" -j"$(nproc)" --target \
    cutefish-compositor cutefish-displayctl cutefish-screenshot \
    cutefish-compositor-translations

step "Building cutefish-auth-helper"
g++ -O3 -DNDEBUG -std=c++20 -I"$SYSROOT/usr/include" \
    src/auth/auth_helper.cpp -o "$BUILD_DIR/cutefish-auth-helper" \
    -L"$SYSROOT/usr/lib/x86_64-linux-gnu" -lpam

# --- Package -----------------------------------------------------------------
STAGE="$WORKDIR/prebuilt-$TAG/root"
ASSET_DIR="$WORKDIR/prebuilt-$TAG"
ASSET="$ASSET_DIR/cutefish-compositor-$TAG-linux-x86_64.tar.gz"
step "Packaging $ASSET"
rm -rf "$STAGE"
mkdir -p "$STAGE/etc/pam.d"
cmake --install "$BUILD_DIR" --prefix "$STAGE/usr" >/dev/null
cp data/cutefish-auth data/cutefish-auth-fingerprint "$STAGE/etc/pam.d/"
tar -czf "$ASSET" -C "$STAGE" usr etc

# --- Publish -----------------------------------------------------------------
NOTES=$(mktemp)
{
    printf 'Prebuilt x86_64 build of this fork (main at %s), built on Debian trixie (glibc 2.41).\n' \
        "$(git rev-parse --short HEAD)"
    if [ -n "$PREV_TAG" ]; then
        printf '\nChanges since %s:\n' "$PREV_TAG"
        git log --oneline "$PREV_TAG..HEAD" --no-merges | sed 's/^/- /'
    fi
    printf '\nInstall with the one-liner (downloads this asset, falls back to building from source):\n\n'
    printf 'curl -fsSL https://raw.githubusercontent.com/selahaddinFurkanYildirim/cutefish-compositor-CustomRes/main/install.sh | bash\n\n'
    printf 'Or manually: extract as root (sudo tar -xzf *.tar.gz -C /), then sudo apt-mark hold cutefish-compositor, then log out and back in.\n'
} > "$NOTES"

step "Publishing release $TAG"
gh release create "$TAG" "$ASSET" --repo "$REPO" \
    --title "Fork prebuilt $(printf '%s' "${TAG#fork-}" | tr '.' '-')" \
    --notes-file "$NOTES"
rm -f "$NOTES"
git fetch origin tag "$TAG" >/dev/null 2>&1 || true

printf '\nReleased: https://github.com/%s/releases/tag/%s\n' "$REPO" "$TAG"
