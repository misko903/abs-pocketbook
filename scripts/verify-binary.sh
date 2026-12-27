#!/usr/bin/env bash
# Checks one built program before anybody installs it. On the reader these
# faults show up as "the app does not start", with no message.
#
#   scripts/verify-binary.sh PROGRAM soft|hard [EXPECTED_STAMP]
set -euo pipefail

FILE="$1"; ABI="$2"; STAMP="${3:-}"
READELF="${READELF:-readelf}"

fail() { echo "$FILE: $*" >&2; exit 1; }

HDR="$("$READELF" -h "$FILE")"
grep -q "Machine:.*ARM" <<<"$HDR" || fail "not an ARM binary"
grep -q "$ABI-float ABI" <<<"$HDR" || fail "wrong float ABI -- it will not load"

DYN="$("$READELF" -d "$FILE")"
for lib in libinkview.so libcurl.so.4 libc.so; do
    grep -q "NEEDED.*$lib" <<<"$DYN" || fail "missing dependency: $lib"
done
if grep -q "NEEDED.*libsqlite3" <<<"$DYN"; then fail "sqlite must be linked statically"; fi
if grep -qE "RPATH|RUNPATH" <<<"$DYN"; then fail "it looks for libraries on the build machine"; fi

# Do not pipe `strings` into `grep -q`: under pipefail that fails on success.
SYMS="$(strings "$FILE")"
if grep -qE "(cover|download)\?token=" <<<"$SYMS"; then fail "token-in-URL format string"; fi
if grep -qE "eyJ[A-Za-z0-9_-]{16,}" <<<"$SYMS"; then fail "embedded JWT"; fi
grep -q "REDACTED" <<<"$SYMS" || fail "log redaction is missing"

VERSION="$(sed -n 's/^#define ABS_CLIENT_VERSION "\(.*\)"$/\1/p' src/core/version.h)"
grep -qxF "$VERSION" <<<"$SYMS" || fail "version $VERSION is not a string of its own"
if [ -n "$STAMP" ]; then
    grep -qxF "$STAMP" <<<"$SYMS" || fail "not stamped with $STAMP"
fi
echo "ok  $FILE: $ABI-float, $VERSION${STAMP:+, build $STAMP}"
