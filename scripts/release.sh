#!/usr/bin/env bash
# Produce the distributable package at release/audiopocketshelf.zip.
#
#   scripts/release.sh                 build, verify, pack
#   scripts/release.sh --allow-dirty   ...even with uncommitted changes
#
# Refuses to produce a package that fails the tests or the checks, because this
# is the file people install without reading the source. The name never changes:
# the app looks for it when it updates itself.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

ALLOW_DIRTY=0
[ "${1:-}" = "--allow-dirty" ] && ALLOW_DIRTY=1

fail() { echo "release: $*" >&2; exit 1; }

# --- 1. the tree must correspond to something ------------------------------
if [ -n "$(git status --porcelain 2>/dev/null)" ]; then
    if [ "$ALLOW_DIRTY" -eq 0 ]; then
        echo "Uncommitted changes. A released binary should match a commit," >&2
        echo "or nobody can tell what is in it. Commit first, or pass" >&2
        echo "--allow-dirty if you know what you are doing." >&2
        exit 1
    fi
    echo "==> WARNING: building from a dirty tree"
fi

COMMIT="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
# A dirty tree stamps a trailing '+' -- see BUILD_ID in the Makefile.
EXPECTED_STAMP="$COMMIT"
git diff --quiet HEAD 2>/dev/null || EXPECTED_STAMP="$COMMIT+"

# --- 2. never ship something the tests reject ------------------------------
echo "==> Running host tests"
make test >/dev/null || fail "tests failed"

# --- 3. build from scratch --------------------------------------------------
echo "==> Building"
python3 -m ziglang version >/dev/null 2>&1 || fail "needs Zig: pip install ziglang==0.15.2"
rm -rf build
./scripts/build.sh >/dev/null || fail "build failed"

# --- 4. verification gates --------------------------------------------------
echo "==> Verifying"
scripts/verify-binary.sh build/audiopocketshelf-allwinner soft "$EXPECTED_STAMP"
scripts/verify-binary.sh build/audiopocketshelf-rk3566 hard "$EXPECTED_STAMP"

echo
echo "==> release/audiopocketshelf.zip, commit $EXPECTED_STAMP"
echo "Install: unpack it to the root of the device, or run scripts/deploy.sh"
