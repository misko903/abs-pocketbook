#!/usr/bin/env bash
# Build inside the amd64 container that can run the SDK's x86_64 toolchain.
# Usage: scripts/build.sh [make-target...]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
. "$REPO_ROOT/scripts/sdk-env.sh"
cd "$REPO_ROOT"

${ABS_SDK_RUN[@]+"${ABS_SDK_RUN[@]}"} make BUILD_ID="$ABS_BUILD_ID" "$@"

# The program for RK3566 readers needs the Zig compiler and no SDK libraries,
# only its headers. Without Zig, build just the one for Allwinner readers.
if [ $# -eq 0 ]; then
    if python3 -m ziglang version >/dev/null 2>&1; then
        ${ABS_SDK_RUN[@]+"${ABS_SDK_RUN[@]}"} sh -c 'mkdir -p build/headers/local build/headers/include &&
            cp -r /SDK/usr/arm-obreey-linux-gnueabi/sysroot/usr/local/include build/headers/local/ &&
            cd /SDK/usr/arm-obreey-linux-gnueabi/sysroot/usr/include &&
            cp -r curl zlib.h zconf.h /work/build/headers/include/'
        make -f rk3566/Makefile SDK_HEADERS=build/headers BUILD_ID="$ABS_BUILD_ID"
        scripts/package.sh
    else
        echo "Zig not found (pip install ziglang==0.15.2): no program for RK3566, no package." >&2
    fi
fi
