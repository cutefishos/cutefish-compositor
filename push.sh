#!/usr/bin/env bash
# Build a prebuilt release from the current tree, push it, and publish it
# on GitHub with the tarball install.sh downloads. The release's changes
# are recorded on top of CHANGES.md and quoted in the release notes.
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
# Build against the local sysroot when there is one, else the system
# packages (as install.sh decides).
USE_SYSROOT=0
if [ -d "$SYSROOT/usr/lib/x86_64-linux-gnu/pkgconfig" ]; then
    USE_SYSROOT=1
    step "Using sysroot at $SYSROOT"
else
    step "No sysroot at $SYSROOT; using system build dependencies"
fi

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

# --- Record this release's changes in CHANGES.md -----------------------------
step "Recording changes in CHANGES.md"
CHANGELOG_SECTION=$(mktemp)
{
    printf '## %s — %s\n\n' "$TAG" "$(date +%Y-%m-%d)"
    if [ -n "$PREV_TAG" ]; then range="$PREV_TAG..HEAD"; else range="HEAD"; fi
    changes=$(git log --reverse --no-merges --format='- %s (%h)' "$range" \
        | grep -vE '^- (chore\(installer\): point prebuilt|docs: changelog|chore\(release\):)' || true)
    if [ -n "$changes" ]; then
        printf '%s\n' "$changes"
    else
        printf -- '- No changes since the previous release.\n'
    fi
    printf '\n'
} > "$CHANGELOG_SECTION"
if [ -f CHANGES.md ]; then
    { head -n 1 CHANGES.md; printf '\n'; cat "$CHANGELOG_SECTION"; tail -n +2 CHANGES.md; } > CHANGES.md.tmp
else
    { printf '# Changelog\n\n'; cat "$CHANGELOG_SECTION"; } > CHANGES.md.tmp
fi
mv CHANGES.md.tmp CHANGES.md
rm -f "$CHANGELOG_SECTION"

# --- Point the installer at the new prebuilt ---------------------------------
step "Bumping install.sh prebuilt tag to $TAG"
sed -i "s|PREBUILT_TAG=\"\${CUTEFISH_FORK_TAG:-[^}]*}\"|PREBUILT_TAG=\"\${CUTEFISH_FORK_TAG:-$TAG}\"|" install.sh
if ! git diff --quiet -- install.sh CHANGES.md; then
    git add install.sh CHANGES.md
    git commit -m "chore(release): changelog and prebuilt bump for $TAG"
fi

step "Pushing main"
git push origin main

# --- Build (Release) ---------------------------------------------------------
CMAKE_ARGS=(-DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF)
PAM_INCLUDE=()
PAM_LIBDIR=()
if [ "$USE_SYSROOT" = "1" ]; then
    export PATH="$SYSROOT/usr/bin:$PATH"
    export LD_LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu"
    export LIBRARY_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu"
    export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
    export PKG_CONFIG_PATH="$SYSROOT/usr/lib/x86_64-linux-gnu/pkgconfig:$SYSROOT/usr/share/pkgconfig"
    CMAKE_ARGS+=(-DCutefishClients_DIR="$SYSROOT/usr/lib/x86_64-linux-gnu/cmake/CutefishClients")
    PAM_INCLUDE=(-I"$SYSROOT/usr/include")
    PAM_LIBDIR=(-L"$SYSROOT/usr/lib/x86_64-linux-gnu")
fi

step "Configuring ($BUILD_DIR)"
rm -f "$BUILD_DIR/CMakeCache.txt"
cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release "${CMAKE_ARGS[@]}"

step "Building"
cmake --build "$BUILD_DIR" -j"$(nproc)" --target \
    cutefish-compositor cutefish-displayctl cutefish-screenshot \
    cutefish-compositor-translations

step "Building cutefish-auth-helper"
g++ -O3 -DNDEBUG -std=c++20 "${PAM_INCLUDE[@]}" \
    src/auth/auth_helper.cpp -o "$BUILD_DIR/cutefish-auth-helper" \
    "${PAM_LIBDIR[@]}" -lpam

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
    section=$(awk -v tag="## $TAG" '$0 ~ "^" tag " " { flag = 1; next } /^## / { flag = 0 } flag' CHANGES.md)
    if [ -n "$(printf '%s' "$section" | tr -d '[:space:]')" ]; then
        printf '\nChanges in this release:\n'
        printf '%s\n' "$section"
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
