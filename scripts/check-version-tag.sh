#!/usr/bin/env sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Fails unless <tag> is EXACTLY the release version string CMake builds:
#
#   check-version-tag.sh <tag> [path/to/CMakeLists.txt]
#
# The release string is "<project VERSION>-<KAARNE_VERSION_PRERELEASE default>"
# read from CMakeLists.txt (e.g. "1.4.0-beta"); an empty pre-release default
# means just "<project VERSION>". The tag is the bare string: no leading "v"
# (kaarne's tag convention is 1.x.0-beta), and "1.4.0" does not match
# "1.4.0-beta". Exit 0 = match, 1 = mismatch (both strings printed), 2 = usage
# or unparsable CMakeLists.txt. The release workflow runs this before building
# so a tag can never ship a binary that reports a different version.
# Windows counterpart: check-version-tag.ps1 (same parsing, same contract).
set -eu

if [ $# -lt 1 ] || [ $# -gt 2 ]; then
    echo "usage: $0 <tag> [CMakeLists.txt]" >&2
    exit 2
fi
TAG="$1"
CMAKELISTS="${2:-$(cd "$(dirname "$0")/.." && pwd)/CMakeLists.txt}"
if [ ! -f "$CMAKELISTS" ]; then
    echo "check-version-tag: not found: $CMAKELISTS" >&2
    exit 2
fi

VERSION=$(grep -Eo 'project\(kaarne[[:space:]]+VERSION[[:space:]]+[0-9]+\.[0-9]+\.[0-9]+' "$CMAKELISTS" \
    | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' | head -n 1 || true)
if [ -z "$VERSION" ]; then
    echo "check-version-tag: no project(kaarne VERSION x.y.z ...) in $CMAKELISTS" >&2
    exit 2
fi
PRE=$(grep -Eo 'set\(KAARNE_VERSION_PRERELEASE[[:space:]]+"[^"]*"' "$CMAKELISTS" | head -n 1 | sed -E 's/.*"([^"]*)"$/\1/' || true)
if [ -n "$PRE" ]; then EXPECTED="$VERSION-$PRE"; else EXPECTED="$VERSION"; fi

if [ "$TAG" = "$EXPECTED" ]; then
    echo "check-version-tag: OK ($TAG)"
    exit 0
fi
echo "check-version-tag: MISMATCH" >&2
echo "  tag:    $TAG" >&2
echo "  CMake:  $EXPECTED  (from $CMAKELISTS)" >&2
echo "  The tag must be the bare release string (no leading 'v')." >&2
exit 1
